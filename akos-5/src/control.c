/**
 * \file control.c
 * \brief Operator console: manages the clients of the server.
 *
 *     ./control [--host 127.0.0.1] [--port 7777]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "proto.h"
#include "io.h"
#include "signals.h"
#include "net_udp.h"

static void usage(const char *prog)
{
    fprintf(stderr, "Использование: %s [--host АДРЕС] [--port ПОРТ]\n", prog);
}

static int resolve_host(const char *host, int port, struct sockaddr_in *out)
{
    memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons((unsigned short)port);
    if (inet_pton(AF_INET, host, &out->sin_addr) == 1)
        return 0;
    struct hostent *he = gethostbyname(host);
    if (!he || he->h_addrtype != AF_INET || !he->h_addr_list[0])
        return -1;
    memcpy(&out->sin_addr, he->h_addr_list[0], sizeof(out->sin_addr));
    return 0;
}

/*
 * Sends the attach and waits for the greeting, retransmitting on the
 * RTO timeout. Returns 0 on success.
 */
static int attach_to_server(int fd, const struct sockaddr_in *srv)
{
    Msg m;
    memset(&m, 0, sizeof(m));
    m.phase = PH_ATTACH;
    m.role = ROLE_CONTROL;
    m.seq = 1;
    m.pid = getpid();

    long long deadline = now_ms() + 30000;
    while (now_ms() < deadline && !sig_stop_requested())
    {
        udp_send_to(fd, srv, &m);
        long long ack_deadline = now_ms() + UDP_RTO_MS;
        while (now_ms() < ack_deadline)
        {
            struct sockaddr_in from;
            Msg in;
            int left = (int)(ack_deadline - now_ms());
            int r = udp_recv_from(fd, &in, &from, left > 0 ? left : 1);
            if (r <= 0)
                continue;
            if (!same_addr(&from, srv) || in.phase != PH_REPLY)
                continue;
            io_printf("%s", in.note);
            return 0;
        }
    }
    return -1;
}

/*
 * Sends one command and waits for the reply that acks its seq,
 * retransmitting the command on the RTO timeout.
 */
static int send_command(int fd, const struct sockaddr_in *srv,
                        unsigned int seq, const char *text)
{
    Msg m;
    memset(&m, 0, sizeof(m));
    m.phase = PH_CMD;
    m.seq = seq;
    m.pid = getpid();
    snprintf(m.note, sizeof(m.note), "%s", text);

    for (int attempt = 0; attempt <= UDP_MAX_RETRIES; ++attempt)
    {
        udp_send_to(fd, srv, &m);
        long long deadline = now_ms() + UDP_RTO_MS;
        while (now_ms() < deadline)
        {
            struct sockaddr_in from;
            Msg in;
            int left = (int)(deadline - now_ms());
            int r = udp_recv_from(fd, &in, &from, left > 0 ? left : 1);
            if (r <= 0)
                continue;
            if (!same_addr(&from, srv))
                continue;
            if (in.phase == PH_ACK)
                continue;
            if (in.phase == PH_REPLY && in.ack == seq)
            {
                io_printf("%s", in.note);
                return 0;
            }
        }
    }
    io_printf("[КОНТРОЛЬ] сервер не отвечает\n");
    return -1;
}

int main(int argc, char **argv)
{
    io_init(STDOUT_FILENO);

    int port = DEFAULT_PORT;
    const char *host = "127.0.0.1";
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--help"))
        {
            usage(argv[0]);
            return 0;
        }
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (!strcmp(argv[i], "--host"))
            host = argv[i + 1];
        else if (!strcmp(argv[i], "--port"))
            port = atoi(argv[i + 1]);
    }
    if (sig_install() != 0)
    {
        fprintf(stderr, "Не удалось установить обработчики сигналов\n");
        return 1;
    }

    struct sockaddr_in srv;
    if (resolve_host(host, port, &srv) != 0)
    {
        io_printf("[КОНТРОЛЬ] неизвестный адрес: %s\n", host);
        return 1;
    }

    io_printf("[КОНТРОЛЬ] подключение к %s:%d...\n", host, port);
    int fd = udp_socket();
    if (fd < 0)
    {
        io_printf("[КОНТРОЛЬ] не удалось создать сокет\n");
        return 1;
    }
    if (attach_to_server(fd, &srv) != 0)
    {
        io_printf("[КОНТРОЛЬ] сервер не отвечает (30 с)\n");
        close(fd);
        return 1;
    }

    io_printf("введите команду (help — справка, Ctrl+D — выход)\n");
    char line[256];
    size_t len = 0;
    unsigned int seq = 1; /* attach was seq 1 */
    for (;;)
    {
        char c;
        ssize_t r = read(STDIN_FILENO, &c, 1);
        if (r <= 0 || sig_stop_requested())
            break;
        if (c != '\n')
        {
            if (len < sizeof(line) - 1)
                line[len++] = c;
            continue;
        }
        line[len] = 0;
        len = 0;
        if (!line[0])
            continue;

        if (!strcmp(line, "quit") || !strcmp(line, "exit"))
            break;
        size_t l = strlen(line);
        line[l] = '\n';
        line[l + 1] = 0;
        if (send_command(fd, &srv, ++seq, line) != 0)
            break;
        if (!strcmp(line, "stop\n"))
            break; /* the server is shutting down */
    }

    close(fd);
    io_printf("[КОНТРОЛЬ] завершение\n");
    return 0;
}
