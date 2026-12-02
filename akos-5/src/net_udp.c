/**
 * \file net_udp.c
 * \brief UDP helpers: datagram send/receive and stop-and-wait reliability.
 */

#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <sys/select.h>
#include <arpa/inet.h>

#include "net_udp.h"

static void set_big_buffers(int fd)
{
    static const int sizes[] = {1 << 20, 256 << 10, 64 << 10};
    size_t i;
    for (i = 0; i < sizeof(sizes) / sizeof(sizes[0]); ++i)
    {
        int sz = sizes[i];
        if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz)) == 0 &&
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz)) == 0)
            return;
    }
}

int udp_bind(int port)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return -1;
    set_big_buffers(fd);
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_ANY);
    sa.sin_port = htons((unsigned short)port);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0)
    {
        close(fd);
        return -1;
    }
    return fd;
}

int udp_socket(void)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0)
        set_big_buffers(fd);
    return fd;
}

int udp_send_to(int fd, const struct sockaddr_in *to, const Msg *m)
{
    ssize_t r = sendto(fd, m, sizeof(*m), 0,
                       (const struct sockaddr *)to, sizeof(*to));
    return r == (ssize_t)sizeof(*m) ? 0 : -1;
}

int udp_recv_from(int fd, Msg *m, struct sockaddr_in *from, int timeout_ms)
{
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(fd, &rfds);
    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (long)(timeout_ms % 1000) * 1000L;
    int r = select(fd + 1, &rfds, NULL, NULL, &tv);
    if (r <= 0)
        return r; /* 0 - timeout, -1 - error */
    socklen_t flen = sizeof(*from);
    ssize_t n = recvfrom(fd, m, sizeof(*m), 0,
                         (struct sockaddr *)from, &flen);
    if (n != (ssize_t)sizeof(*m))
        return -1; /* truncated datagram - treat as error/loss */
    return 1;
}

int udp_send_ack(int fd, const struct sockaddr_in *to, unsigned int seq)
{
    Msg a;
    memset(&a, 0, sizeof(a));
    a.phase = PH_ACK;
    a.ack = seq;
    return udp_send_to(fd, to, &a);
}

int udp_wait_ack(int fd, const struct sockaddr_in *to, Msg *m)
{
    int attempt;
    for (attempt = 0; attempt <= UDP_MAX_RETRIES; ++attempt)
    {
        if (udp_send_to(fd, to, m) != 0)
            return -1;
        /* Wait one RTO for the ack */
        int left = UDP_RTO_MS;
        while (left > 0)
        {
            struct sockaddr_in from;
            Msg in;
            int t = left > 100 ? 100 : left;
            int r = udp_recv_from(fd, &in, &from, t);
            left -= t;
            if (r == 0)
                continue;
            if (r < 0)
                return -1;
            /* A stale duplicate of our own message coming back would be
             * odd, but ack anything that looks like our peer answering */
            if (in.phase == PH_ACK && in.ack == m->seq &&
                same_addr(&from, to))
                return 0;
            /* Unrelated datagram (e.g. a phase reply racing its ack):
             * confirm receipt and keep waiting for our ack. */
            if (in.phase != PH_ACK)
                udp_send_ack(fd, &from, in.seq);
        }
    }
    return -1;
}

int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b)
{
    return a->sin_family == b->sin_family &&
           a->sin_port == b->sin_port &&
           a->sin_addr.s_addr == b->sin_addr.s_addr;
}

void sleep_ms(int ms)
{
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}

long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}
