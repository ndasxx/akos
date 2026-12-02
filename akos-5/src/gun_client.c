/**
 * \file gun_client.c
 * \brief Gun client: talks to the server over UDP.
 *
 * Started independently of the server, in any order:
 *     ./gun_client --id 1 [--host 127.0.0.1] [--port 7777]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <netdb.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "proto.h"
#include "logic.h"
#include "rng.h"
#include "io.h"
#include "signals.h"
#include "net_udp.h"

/** \brief Server silence after which the client gives up, ms */
#define LOSS_TIMEOUT_MS 30000

static void usage(const char *prog)
{
    fprintf(stderr, "Использование: %s --id N [--host АДРЕС] [--port ПОРТ]\n", prog);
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

int main(int argc, char **argv)
{
    io_init(STDOUT_FILENO);

    int id = 0, port = DEFAULT_PORT;
    const char *host = "127.0.0.1";
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--help"))
        {
            usage(argv[0]);
            return 0;
        }
    for (int i = 1; i + 1 < argc; ++i)
    {
        if (!strcmp(argv[i], "--id"))
            id = atoi(argv[i + 1]);
        else if (!strcmp(argv[i], "--host"))
            host = argv[i + 1];
        else if (!strcmp(argv[i], "--port"))
            port = atoi(argv[i + 1]);
    }
    if (id < 1)
    {
        usage(argv[0]);
        return 1;
    }
    if (sig_install() != 0)
    {
        fprintf(stderr, "Не удалось установить обработчики сигналов\n");
        return 1;
    }

    struct sockaddr_in srv;
    if (resolve_host(host, port, &srv) != 0)
    {
        io_printf("[GUN#%-2d ] неизвестный адрес: %s\n", id, host);
        return 1;
    }

    io_printf("[GUN#%-2d ] подключение к %s:%d...\n", id, host, port);
    int fd = udp_socket();
    if (fd < 0)
    {
        io_printf("[GUN#%-2d ] не удалось создать сокет\n", id);
        return 1;
    }

    Msg m;
    memset(&m, 0, sizeof(m));
    m.phase = PH_ATTACH;
    m.role = ROLE_GUN;
    m.seq = 1;
    m.id = id;
    m.pid = getpid();

    long long attach_deadline = now_ms() + 30000;
    int attached = 0;
    while (!attached && now_ms() < attach_deadline && !sig_stop_requested())
    {
        udp_send_to(fd, &srv, &m);
        long long ack_deadline = now_ms() + UDP_RTO_MS;
        while (now_ms() < ack_deadline)
        {
            struct sockaddr_in from;
            Msg in;
            int left = (int)(ack_deadline - now_ms());
            int r = udp_recv_from(fd, &in, &from, left > 0 ? left : 1);
            if (r <= 0)
                continue;
            if (!same_addr(&from, &srv))
                continue;
            if (in.phase == PH_ACK)
                continue;
            if (in.phase == PH_KICK)
            {
                io_printf("[GUN#%-2d ] подключение отклонено: %s\n", id, in.note);
                close(fd);
                return 1;
            }
            if (in.phase == PH_WELCOME)
            {
                io_printf("[GUN#%-2d ] подключено (такт %lld, pid сервера %d)\n",
                          id, in.tick, (int)in.pid);
                m = in;
                attached = 1;
                break;
            }
        }
    }
    if (!attached)
    {
        io_printf("[GUN#%-2d ] сервер не отвечает (30 с)\n", id);
        close(fd);
        return 1;
    }

    Rng rng;
    rng_seed(&rng, m.seed ^ (0x85EBCA6Bu * (unsigned int)(id + 1)));
    unsigned int srv_seq = m.seq;
    unsigned int my_seq = 1;
    Msg last_reply;
    memset(&last_reply, 0, sizeof(last_reply));
    long long loss_ms = 0;

    for (;;)
    {
        struct sockaddr_in from;
        int r = udp_recv_from(fd, &m, &from, 1000);
        if (r == 0)
        {
            if (sig_stop_requested())
                break;
            loss_ms += 1000;
            if (loss_ms >= LOSS_TIMEOUT_MS)
            {
                io_printf("[GUN#%-2d ] связь с сервером потеряна\n", id);
                break;
            }
            continue;
        }
        if (r < 0)
            continue;
        if (!same_addr(&from, &srv))
            continue;

        loss_ms = 0;
        if (m.phase == PH_ACK)
            continue;
        if (m.seq == srv_seq && last_reply.phase != 0)
        {
            udp_send_to(fd, &srv, &last_reply);
            continue;
        }
        srv_seq = m.seq;
        udp_send_ack(fd, &srv, m.seq);

        if (m.phase == PH_KICK)
        {
            io_printf("[GUN#%-2d ] отключён сервером: %s\n", id, m.note);
            break;
        }
        if (m.stop || m.phase == PH_STOP)
        {
            io_printf("[GUN#%-2d ] сервер завершил работу (%s)\n", id, m.note);
            break;
        }

        if (m.phase == PH_OBSERVE)
        {
            Oreshnik g = m.gun;
            gun_decide_observe(&m.field, m.tanks, m.tank_count,
                               g.x, g.y, g.range,
                               &g.has_target, &g.target_id,
                               &g.last_x, &g.last_y,
                               &g.prev_x, &g.prev_y);
            if (g.has_target)
                io_printf("[GUN#%-2d ] наблюдение: цель #%d в (%d,%d)\n",
                          id, g.target_id, g.last_x, g.last_y);
            else
                io_printf("[GUN#%-2d ] наблюдение: целей в радиусе нет\n", id);

            memset(&last_reply, 0, sizeof(last_reply));
            last_reply.phase = PH_OBSERVE;
            last_reply.seq = ++my_seq;
            last_reply.id = id;
            last_reply.tick = m.tick;
            last_reply.gun = g;
            udp_send_to(fd, &srv, &last_reply);
        }
        else if (m.phase == PH_FIRE)
        {
            int ax = -1, ay = -1;
            if (m.tick >= m.gun.next_fire)
                gun_decide_aim(m.gun.strategy, m.gun.last_x, m.gun.last_y,
                               m.gun.prev_x, m.gun.prev_y, m.gun.accuracy,
                               m.field.w, m.field.h, &rng, &ax, &ay);
            if (ax >= 0)
                io_printf("[GUN#%-2d ] прицел -> (%d,%d)\n", id, ax, ay);
            else
                io_printf("[GUN#%-2d ] перезарядка (такт %lld < %lld)\n",
                          id, m.tick, m.gun.next_fire);

            memset(&last_reply, 0, sizeof(last_reply));
            last_reply.phase = PH_FIRE;
            last_reply.seq = ++my_seq;
            last_reply.id = id;
            last_reply.tick = m.tick;
            last_reply.ax = ax;
            last_reply.ay = ay;
            udp_send_to(fd, &srv, &last_reply);
        }
    }
    close(fd);
    if (sig_stop_requested())
        io_printf("[GUN#%-2d ] завершение по сигналу\n", id);
    return 0;
}
