// SPDX-License-Identifier: GPL-2.0-only
/* MMS HTTP transport.  Minimal: plain TCP, HTTP/1.1 POST/GET.
 *
 * For MMSC operation (Beeline RU):
 *   APN: mms.beeline.ru
 *   MMSC: http://mms
 *   Proxy: 192.168.94.23:8080
 *
 * The binary MMS PDU is sent as HTTP POST body via the proxy.
 * Incoming MMS: NotificationInd arrives as WAP push over SMS, then the
 * content-location URL is fetched via HTTP GET (through the proxy).
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <sys/poll.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>

#include "modemd.h"

static void mms_log(const char *fmt, ...)
{
    FILE *f = fopen("/var/log/fplus-t800-modem.log", "a");
    va_list ap;

    if (!f)
        return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

static void learn_from_header(const char *resp)
{
    const char *p = strstr(resp, "x-nokia-mmsc-from:");
    char num[64];
    size_t n = 0;

    if (!p)
        return;
    p += strlen("x-nokia-mmsc-from:");
    while (*p == ' ' || *p == '\t')
        p++;
    while (*p && *p != '\r' && *p != '\n' && *p != '/' && n + 1 < sizeof(num))
        num[n++] = *p++;
    num[n] = 0;
    if (num[0] != '+' || n < 7)
        return;
    for (size_t i = 1; i < n; i++)
        if (num[i] < '0' || num[i] > '9')
            return;
    FILE *f = fopen("/var/lib/fplus-t800-modem/msisdn", "w");

    if (f) {
        fprintf(f, "%s\n", num);
        fclose(f);
    }
}

/* ---------- socket helpers ---------- */

static int tcp_connect_addr(const struct sockaddr *sa, socklen_t salen,
                            int timeout_ms)
{
    int fd = socket(sa->sa_family, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    if (connect(fd, sa, salen) < 0) {
        if (errno != EINPROGRESS) {
            close(fd);
            return -1;
        }
        struct pollfd pfd = { .fd = fd, .events = POLLOUT };
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) {
            close(fd);
            return -1;
        }
        int err = 0;
        socklen_t elen = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err) {
            close(fd);
            return -1;
        }
    }
    fcntl(fd, F_SETFL, flags);
    return fd;
}

static int tcp_connect(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints = {
        .ai_family = AF_UNSPEC,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *ai;
    char port_str[16];
    int fd = -1;

    /* Proxy/MMSC are usually IPv4 literals: skip the resolver (and static
     * glibc's NSS dependency) for them. */
    {
        struct sockaddr_in sin;

        memset(&sin, 0, sizeof(sin));
        sin.sin_family = AF_INET;
        sin.sin_port = htons((uint16_t)port);
        if (inet_pton(AF_INET, host, &sin.sin_addr) == 1)
            return tcp_connect_addr((struct sockaddr *)&sin, sizeof(sin), timeout_ms);
    }

    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &ai) != 0)
        return -1;

    for (struct addrinfo *rp = ai; rp; rp = rp->ai_next) {
        fd = tcp_connect_addr(rp->ai_addr, rp->ai_addrlen, timeout_ms);
        if (fd >= 0)
            break;
    }
    freeaddrinfo(ai);
    return fd;
}

static int http_read_response(int fd, char *buf, size_t buf_len, int timeout_ms)
{
    size_t off = 0;
    int in_body = 0, content_len = -1;

    while (off + 1 < buf_len) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);

        if (pr <= 0)
            break;
        ssize_t n = read(fd, buf + off, buf_len - 1 - off);
        if (n <= 0)
            break;
        off += (size_t)n;
        buf[off] = 0;

        if (!in_body) {
            char *hdr_end = strstr(buf, "\r\n\r\n");
            if (hdr_end) {
                in_body = 1;
                /* Check Content-Length */
                const char *cl = strstr(buf, "Content-Length:");
                if (cl && cl < hdr_end)
                    content_len = atoi(cl + 15);
            }
        }
        if (in_body && content_len >= 0) {
            char *hdr_end = strstr(buf, "\r\n\r\n");
            size_t body_start = hdr_end ? (size_t)(hdr_end - buf) + 4 : 0;
            if (off - body_start >= (size_t)content_len)
                break;
        } else if (in_body && off >= 8 && buf[off-1] == '\n') {
            /* No Content-Length: read until close */
            break;
        }
    }
    buf[off] = 0;
    return off > 0 ? 0 : -1;
}

/* ---------- HTTP POST (binary) ---------- */

static int http_post(int fd, const char *host, const char *path,
                     const unsigned char *body, size_t body_len)
{
    size_t cap = body_len + 1024;
    char *req = malloc(cap);
    int n, rc;

    if (!req)
        return -1;

    n = snprintf(req, cap,
        "POST %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Content-Type: application/vnd.wap.mms-message\r\n"
        "Content-Length: %zu\r\n"
        "Connection: close\r\n"
        "\r\n",
        path ? path : "/", host, body_len);

    if (n < 0 || (size_t)n + body_len >= cap) {
        free(req);
        return -1;
    }

    memcpy(req + n, body, body_len);
    n += (int)body_len;

    if (write(fd, req, (size_t)n) < 0) {
        free(req);
        return -1;
    }
    free(req);

    char resp[4096];
    if (http_read_response(fd, resp, sizeof(resp), 30000) < 0) {
        mms_log("modemd: mms POST: no response from proxy\n");
        return -1;
    }

    int ok = (strstr(resp, "200 ") || strstr(resp, "HTTP/1.1 200") ||
              strstr(resp, "201 ") || strstr(resp, "HTTP/1.1 201"));
    if (ok)
        learn_from_header(resp);
    mms_log("modemd: mms POST response (%s): %.600s\n",
            ok ? "accepted" : "rejected", resp);
    return ok ? 0 : -1;
}

/* ---------- HTTP GET (binary safe) ---------- */

static int read_full(int fd, unsigned char *buf, size_t len, int timeout_ms)
{
    size_t got = 0;

    while (got < len) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, timeout_ms);

        if (pr <= 0)
            return -1;
        ssize_t n = read(fd, buf + got, len - got);

        if (n <= 0)
            return -1;
        got += (size_t)n;
    }
    return 0;
}

static int http_get(int fd, const char *host, const char *path,
                    unsigned char *out, size_t *out_len)
{
    char req[1024];
    int n = snprintf(req, sizeof(req),
        "GET %s HTTP/1.1\r\n"
        "Host: %s\r\n"
        "Connection: close\r\n"
        "\r\n",
        path ? path : "/", host);

    if (n <= 0 || n >= (int)sizeof(req) || write(fd, req, (size_t)n) < 0)
        return -1;

    char hdr[4096];
    size_t hlen = 0;

    while (hlen + 1 < sizeof(hdr)) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 30000);

        if (pr <= 0)
            return -1;
        ssize_t r = read(fd, hdr + hlen, 1);

        if (r <= 0)
            return -1;
        hlen++;
        hdr[hlen] = 0;
        if (hlen >= 4 && !memcmp(hdr + hlen - 4, "\r\n\r\n", 4))
            break;
    }
    if (!strstr(hdr, "200 ") && !strstr(hdr, "HTTP/1.1 200") &&
        !strstr(hdr, "201 ") && !strstr(hdr, "HTTP/1.1 201"))
        return -1;

    long clen = -1;
    const char *cl = strstr(hdr, "Content-Length:");
    if (!cl)
        cl = strstr(hdr, "content-length:");
    if (cl)
        clen = strtol(cl + 15, NULL, 10);

    if (clen >= 0) {
        if ((size_t)clen > *out_len)
            return -1;
        if (read_full(fd, out, (size_t)clen, 30000) < 0)
            return -1;
        *out_len = (size_t)clen;
        return 0;
    }

    /* No Content-Length: read until close */
    size_t got = 0;
    while (got < *out_len) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN };
        int pr = poll(&pfd, 1, 15000);

        if (pr <= 0)
            break;
        ssize_t r = read(fd, out + got, *out_len - got);

        if (r <= 0)
            break;
        got += (size_t)r;
    }
    if (!got)
        return -1;
    *out_len = got;
    return 0;
}

/* ---------- URL parser ---------- */

/* Parse http://host[:port]/path into components.
 * Returns 0 on success. */
static int parse_mmsc_url(const char *mmsc_url,
                          char *host_out, size_t host_len,
                          int *port_out,
                          const char **path_out)
{
    const char *p = mmsc_url;

    if (!p || strncmp(p, "http://", 7) != 0)
        return -1;
    p += 7;

    const char *slash = strchr(p, '/');
    size_t hlen;

    if (slash) {
        hlen = (size_t)(slash - p);
        *path_out = slash;
    } else {
        hlen = strlen(p);
        *path_out = "/";
    }

    if (hlen >= host_len)
        hlen = host_len - 1;

    /* Extract host and optional port */
    const char *colon = (const char *)memchr(p, ':', hlen);
    if (colon) {
        size_t host_part = (size_t)(colon - p);
        if (host_part >= host_len) host_part = host_len - 1;
        memcpy(host_out, p, host_part);
        host_out[host_part] = 0;
        *port_out = atoi(colon + 1);
    } else {
        memcpy(host_out, p, hlen);
        host_out[hlen] = 0;
        *port_out = 80;
    }
    return 0;
}

/* ---------- public API ---------- */

int modemd_mms_send_to_mmsc(const char *to, const char *text,
                            const unsigned char *attachment, size_t att_len,
                            const char *mmsc_url,
                            const char *proxy_addr,
                            const char *subject)
{
    unsigned char *pdu_bin = NULL;
    char *pdu_hex = NULL;
    size_t pdu_cap;
    int rc;
    size_t pdu_len;

    if (!to || !text || !mmsc_url)
        return -1;

    pdu_cap = att_len + strlen(text) + strlen(to) + 4096;
    if (pdu_cap < att_len)
        return -1;
    pdu_hex = malloc(pdu_cap * 2 + 1);
    pdu_bin = malloc(pdu_cap);
    if (!pdu_hex || !pdu_bin) {
        free(pdu_hex);
        free(pdu_bin);
        return -1;
    }

    /* Encode PDU */
    rc = modemd_mms_encode_submit(to, text, attachment, att_len,
                                  mmsc_url, subject, pdu_hex, pdu_cap * 2 + 1);
    if (rc < 0) {
        free(pdu_hex);
        free(pdu_bin);
        return -1;
    }

    /* Convert hex back to binary for HTTP body */
    pdu_len = strlen(pdu_hex) / 2;
    if (pdu_len > pdu_cap) {
        free(pdu_hex);
        free(pdu_bin);
        return -1;
    }
    for (size_t i = 0; i < pdu_len; i++) {
        pdu_bin[i] = (unsigned char)(
            (mms_hexval_public(pdu_hex[i * 2]) << 4) |
             mms_hexval_public(pdu_hex[i * 2 + 1]));
    }
    free(pdu_hex);
    pdu_hex = NULL;

    /* Parse MMSC URL */
    char mmsc_host[256];
    int mmsc_port = 80;
    const char *mmsc_path = "/";

    if (parse_mmsc_url(mmsc_url, mmsc_host, sizeof(mmsc_host),
                       &mmsc_port, &mmsc_path) < 0) {
        free(pdu_bin);
        return -1;
    }

    /* Determine where to connect */
    const char *connect_host;
    int connect_port;

    char proxy_host[256];
    int proxy_port = 8080;

    if (proxy_addr && *proxy_addr) {
        const char *colon = strrchr(proxy_addr, ':');
        size_t phlen;

        if (colon) {
            phlen = (size_t)(colon - proxy_addr);
            proxy_port = atoi(colon + 1);
        } else {
            phlen = strlen(proxy_addr);
        }
        if (phlen >= sizeof(proxy_host)) phlen = sizeof(proxy_host) - 1;
        memcpy(proxy_host, proxy_addr, phlen);
        proxy_host[phlen] = 0;
        connect_host = proxy_host;
        connect_port = proxy_port;
    } else {
        connect_host = mmsc_host;
        connect_port = mmsc_port;
    }

    /* Connect */
    int fd = tcp_connect(connect_host, connect_port, 15000);
    if (fd < 0) {
        mms_log("modemd: mms proxy connect failed (%s:%d): %s\n",
                connect_host, connect_port, strerror(errno));
        free(pdu_bin);
        return -1;
    }

    /* HTTP POST. With a proxy the Request-URI must be the full URL. */
    if (proxy_addr && *proxy_addr) {
        char full_url[512];
        snprintf(full_url, sizeof(full_url), "http://%s:%d%s",
                 mmsc_host, mmsc_port, mmsc_path);
        rc = http_post(fd, mmsc_host, full_url, pdu_bin, pdu_len);
    } else {
        rc = http_post(fd, mmsc_host, mmsc_path, pdu_bin, pdu_len);
    }

    close(fd);
    free(pdu_bin);
    return rc;
}

int modemd_mms_retrieve(const char *url, const char *proxy_addr,
                        unsigned char *out, size_t *out_len)
{
    if (!url || !out || !out_len || !*out_len)
        return -1;

    /* Parse URL */
    const char *p = url;
    if (strncmp(p, "http://", 7) != 0 && strncmp(p, "https://", 8) != 0)
        return -1;
    if (strncmp(p, "https://", 8) == 0)
        p += 8;
    else
        p += 7;

    const char *slash = strchr(p, '/');
    size_t hlen;
    char host[256];
    int port = 80;
    const char *path;

    if (slash) {
        hlen = (size_t)(slash - p);
        path = slash;
    } else {
        hlen = strlen(p);
        path = "/";
    }

    if (hlen >= sizeof(host)) hlen = sizeof(host) - 1;
    const char *colon = (const char *)memchr(p, ':', hlen);
    if (colon) {
        size_t hp = (size_t)(colon - p);
        if (hp >= sizeof(host)) hp = sizeof(host) - 1;
        memcpy(host, p, hp);
        host[hp] = 0;
        port = atoi(colon + 1);
    } else {
        memcpy(host, p, hlen);
        host[hlen] = 0;
    }

    /* Connect */
    const char *chost;
    int cport;
    char proxy_h[256];

    if (proxy_addr && *proxy_addr) {
        const char *colon = strrchr(proxy_addr, ':');
        size_t phlen;
        if (colon) {
            phlen = (size_t)(colon - proxy_addr);
            cport = atoi(colon + 1);
        } else {
            phlen = strlen(proxy_addr);
            cport = 8080;
        }
        if (phlen >= sizeof(proxy_h)) phlen = sizeof(proxy_h) - 1;
        memcpy(proxy_h, proxy_addr, phlen);
        proxy_h[phlen] = 0;
        chost = proxy_h;
        cport = cport;
    } else {
        chost = host;
        cport = port;
    }

    int fd = tcp_connect(chost, cport, 15000);
    if (fd < 0)
        return -1;

    int rc;
    if (proxy_addr && *proxy_addr) {
        char full_url[1024];
        snprintf(full_url, sizeof(full_url), "http://%s:%d%s", host, port, path);
        rc = http_get(fd, host, full_url, out, out_len);
    } else {
        rc = http_get(fd, host, path, out, out_len);
    }

    close(fd);
    return rc;
}