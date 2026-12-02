/**
 * \file monitor.c
 * \brief Monitor client: the integrated view of the simulation.
 *
 *     ./monitor [--host 127.0.0.1] [--port 7777]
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
#include "field.h"
#include "net_udp.h"

/** \brief Server silence after which the monitor gives up, ms */
#define LOSS_TIMEOUT_MS 30000

static void print_snapshot(const Msg *m)
{
    io_printf("\n[МОНИТОР] ===== такт %lld =====\n", m->tick);

    char buf[4096];
    field_print(&m->field, buf, sizeof(buf));
    io_printf("%s", buf);

    io_printf("Танки:\n");
    for (int i = 0; i < m->tank_count; ++i)
    {
        const Tank *t = &m->tanks[i];
        io_printf("  #%d %-11s hp %d/%d  позиция (%d,%d)  шагов %lld\n",
                  t->id, t->alive ? "жив" : "УНИЧТОЖЕН",
                  t->hp, t->max_hp, t->x, t->y, t->moved_cells);
    }

    io_printf("Орудия:\n");
    for (int i = 0; i < m->gun_count; ++i)
    {
        const Oreshnik *g = &m->guns[i];
        io_printf("  #%d патронов %2d  выстрелов %lld  цель: %s",
                  g->id, g->ammo, g->shots_fired,
                  g->has_target ? "есть" : "нет");
        if (g->has_target)
            io_printf(" (последняя позиция %d,%d)", g->last_x, g->last_y);
        io_printf("\n");
    }

    int flying = 0;
    for (int i = 0; i < MAX_PROJECTILES; ++i)
        flying += m->projectiles[i].alive != 0;
    io_printf("Снарядов в полёте: %d\n", flying);
    io_printf("Статистика: выстрелов %lld, попаданий %lld, промахов %lld, "
              "танков уничтожено %lld\n",
              m->stats.shots_total, m->stats.shots_hit,
              m->stats.shots_missed, m->stats.tanks_destroyed);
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

    int port = DEFAULT_PORT;
    const char *host = "127.0.0.1";
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--help"))
        {
            fprintf(stderr, "Использование: %s [--host АДРЕС] [--port ПОРТ]\n",
                    argv[0]);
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
        io_printf("[МОНИТОР] неизвестный адрес: %s\n", host);
        return 1;
    }

    io_printf("[МОНИТОР] подключение к %s:%d...\n", host, port);
    int fd = udp_socket();
    if (fd < 0)
    {
        io_printf("[МОНИТОР] не удалось создать сокет\n");
        return 1;
    }

    Msg m;
    memset(&m, 0, sizeof(m));
    m.phase = PH_ATTACH;
    m.role = ROLE_MONITOR;
    m.seq = 1;
    m.pid = getpid();

    /* Retransmit the attach until the first snapshot arrives */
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
            if (!same_addr(&from, &srv) || in.phase == PH_ACK)
                continue;
            if (in.phase == PH_MON || in.phase == PH_STOP)
            {
                m = in;
                attached = 1;
                break;
            }
        }
    }
    if (!attached)
    {
        io_printf("[МОНИТОР] сервер не отвечает (30 с)\n");
        close(fd);
        return 1;
    }

    unsigned int srv_seq = m.seq; /* the snapshot that confirmed the attach */
    long long loss_ms = 0;

    for (;;)
    {
        if (m.phase == PH_STOP || m.stop)
        {
            print_snapshot(&m);
            io_printf("[МОНИТОР] сервер завершил работу (%s)\n", m.note);
            break;
        }
        if (m.phase == PH_MON)
            print_snapshot(&m);

        struct sockaddr_in from;
        int r = udp_recv_from(fd, &m, &from, 1000);
        if (r == 0)
        {
            if (sig_stop_requested())
                break;
            loss_ms += 1000;
            if (loss_ms >= LOSS_TIMEOUT_MS)
            {
                io_printf("[МОНИТОР] связь с сервером потеряна\n");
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
        if (m.seq == srv_seq)
            continue;
        srv_seq = m.seq;
        udp_send_ack(fd, &srv, m.seq);
    }

    close(fd);
    return 0;
}
