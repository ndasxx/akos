/**
 * \file server.c
 * \brief Simulation server: UDP coordinator (field + tick loop).
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <time.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#include "common.h"
#include "state.h"
#include "cfg.h"
#include "logic.h"
#include "io.h"
#include "log.h"
#include "stats.h"
#include "signals.h"
#include "field.h"
#include "proto.h"
#include "net_udp.h"

/** \brief Capacity of the monitor table */
#define MAX_MON 32

/** \brief Capacity of the control table */
#define MAX_CTL 8

/**
 * \brief One entity slot (tank or gun).
 *
 * There is no file descriptor - the slot is bound to the client's socket
 * address. `rseq` is the last sequence number received from the client
 * (duplicate filter), `sseq` the last one sent to it.
 */
typedef struct
{
    struct sockaddr_in addr; /**< Client address, valid while on != 0 */
    int on;                  /**< Non-zero: the slot is occupied */
    pid_t pid;               /**< Client PID from PH_ATTACH */
    unsigned int rseq;       /**< Last received seq (dedup) */
    unsigned int sseq;       /**< Last sent seq */
} Slot;

static SharedState *g_st = NULL; /**< Authoritative state, lives only here */
static int g_sock = -1;          /**< The single UDP socket */

static Slot g_tank_slot[MAX_TANKS];
static Slot g_gun_slot[MAX_GUNS];

static struct sockaddr_in g_mon_addr[MAX_MON]; /**< Monitor addresses */
static unsigned int g_mon_sseq[MAX_MON];       /**< Per-monitor send seq */
static int g_mon_count = 0;

static struct sockaddr_in g_ctl_addr[MAX_CTL]; /**< Control addresses */
static char g_ctl_buf[MAX_CTL][512];           /**< Line accumulation */
static size_t g_ctl_len[MAX_CTL];
static unsigned int g_ctl_rseq[MAX_CTL]; /**< Dedup of commands */
static unsigned int g_ctl_sseq[MAX_CTL]; /**< Reply seq */
static char g_ctl_cached[MAX_CTL][512];  /**< Last reply (dup resend) */
static int g_ctl_count = 0;

static int g_port = DEFAULT_PORT;

/* ------------------------------------------------------------------ */
/* Small utilities                                                    */
/* ------------------------------------------------------------------ */

static Slot *slot_of(char role, int id)
{
    if (role == ROLE_TANK && id >= 1 && id <= g_st->tank_count)
        return &g_tank_slot[id - 1];
    if (role == ROLE_GUN && id >= 1 && id <= g_st->gun_count)
        return &g_gun_slot[id - 1];
    return NULL;
}

static Slot *slot_by_addr(char role, const struct sockaddr_in *from)
{
    int n = (role == ROLE_TANK) ? g_st->tank_count : g_st->gun_count;
    Slot *s = (role == ROLE_TANK) ? g_tank_slot : g_gun_slot;
    for (int i = 0; i < n; ++i)
        if (s[i].on && same_addr(&s[i].addr, from))
            return &s[i];
    return NULL;
}

static int mon_by_addr(const struct sockaddr_in *from)
{
    for (int i = 0; i < g_mon_count; ++i)
        if (same_addr(&g_mon_addr[i], from))
            return i;
    return -1;
}

static int ctl_by_addr(const struct sockaddr_in *from)
{
    for (int i = 0; i < g_ctl_count; ++i)
        if (same_addr(&g_ctl_addr[i], from))
            return i;
    return -1;
}

static int entity_connected(char role, int id)
{
    Slot *s = slot_of(role, id);
    return s && s->on;
}

static int attached_count(void)
{
    int n = 0;
    for (int i = 0; i < g_st->tank_count; ++i)
        n += g_tank_slot[i].on;
    for (int i = 0; i < g_st->gun_count; ++i)
        n += g_gun_slot[i].on;
    return n;
}

static void srv_delay(int ms)
{
    if (ms <= 0)
        return;
    sleep_ms(ms);
}

/* ------------------------------------------------------------------ */
/* Message builders                                                   */
/* ------------------------------------------------------------------ */

/* Fills the common part of a phase context for one entity. */
static void fill_ctx(Msg *m, int phase, char role, int id)
{
    memset(m, 0, sizeof(*m));
    m->phase = phase;
    m->id = id;
    m->pid = getpid();
    m->tick = g_st->tick;
    m->seed = g_st->seed;
    m->field = g_st->field;
    memcpy(m->tanks, g_st->tanks, sizeof(m->tanks));
    m->tank_count = g_st->tank_count;
    if (role == ROLE_GUN)
        m->gun = g_st->guns[id - 1];
}

/* Builds the full integrated snapshot sent to the monitors. */
static void fill_mon(Msg *m)
{
    memset(m, 0, sizeof(*m));
    m->phase = PH_MON;
    m->pid = getpid();
    m->tick = g_st->tick;
    m->seed = g_st->seed;
    m->field = g_st->field;
    memcpy(m->tanks, g_st->tanks, sizeof(m->tanks));
    m->tank_count = g_st->tank_count;
    memcpy(m->guns, g_st->guns, sizeof(m->guns));
    m->gun_count = g_st->gun_count;
    memcpy(m->projectiles, g_st->projectiles, sizeof(m->projectiles));
    m->stats = g_st->stats;
    m->reason = g_st->reason;
}

/* Sends a message to an address `times` times with a small gap -
 * fire-and-forget reliability for terminal messages (KICK/STOP). */
static void send_times(const struct sockaddr_in *to, Msg *m, int times)
{
    for (int i = 0; i < times; ++i)
    {
        udp_send_to(g_sock, to, m);
        if (i + 1 < times)
            srv_delay(100);
    }
}

/* Forward declaration: dispatch() is used by mon_push/run_phase waits. */
static void dispatch(const Msg *m, const struct sockaddr_in *from);

/* ------------------------------------------------------------------ */
/* Monitors                                                           */
/* ------------------------------------------------------------------ */

/*
 * Pushes the tick snapshot to every monitor and waits for its ACK,
 * retransmitting on the RTO timeout. A monitor that stays silent through
 * several attempts is considered dead and dropped (this is how a
 * kill -9'ed monitor is noticed - UDP has no EOF). Unrelated datagrams
 * arriving while we wait (attaches, operator commands) are dispatched.
 */
static void mon_push(int final)
{
    if (g_mon_count == 0)
        return;
    Msg m;
    fill_mon(&m);
    for (int i = 0; i < g_mon_count;)
    {
        Msg snap = m;
        snap.seq = ++g_mon_sseq[i];
        int attempt, alive = 0;
        for (attempt = 0; attempt < 3 && !alive; ++attempt)
        {
            udp_send_to(g_sock, &g_mon_addr[i], &snap);
            long long deadline = now_ms() + UDP_RTO_MS;
            while (now_ms() < deadline && !alive && !sig_stop_requested())
            {
                struct sockaddr_in from;
                Msg in;
                int left = (int)(deadline - now_ms());
                int r = udp_recv_from(g_sock, &in, &from, left > 0 ? left : 1);
                if (r == 0)
                    continue;
                if (r < 0)
                    break;
                if (in.phase == PH_ACK && same_addr(&from, &g_mon_addr[i]) &&
                    in.ack == snap.seq)
                {
                    alive = 1;
                    break;
                }
                dispatch(&in, &from);
            }
        }
        if (alive)
        {
            ++i;
            continue;
        }
        if (final)
        {
            ++i;
            continue;
        }
        io_printf("[СЕРВЕР ] монитор (%s:%d) не отвечает — отключён\n",
                  inet_ntoa(g_mon_addr[i].sin_addr),
                  ntohs(g_mon_addr[i].sin_port));
        g_mon_addr[i] = g_mon_addr[--g_mon_count];
        g_mon_sseq[i] = g_mon_sseq[g_mon_count];
    }
}

/* ------------------------------------------------------------------ */
/* Entity connect/disconnect                                          */
/* ------------------------------------------------------------------ */

/* Sends PH_KICK and frees the slot - the entity is forgotten by address. */
static void kick_entity(char role, int id, const char *note)
{
    Slot *s = slot_of(role, id);
    if (!s || !s->on)
        return;
    Msg m;
    memset(&m, 0, sizeof(m));
    m.phase = PH_KICK;
    m.id = id;
    m.pid = getpid();
    snprintf(m.note, sizeof(m.note), "%s", note ? note : "отключён оператором");
    send_times(&s->addr, &m, 3);
    s->on = 0;
    s->pid = 0;
    io_printf("[СЕРВЕР ] %s #%d отключён (%s)\n",
              role == ROLE_TANK ? "танк" : "орудие", id, m.note);
}

/* Handles a naturally lost entity (silent through the grace period). */
static void detach_entity(char role, int id)
{
    Slot *s = slot_of(role, id);
    if (!s || !s->on)
        return;
    s->on = 0;
    s->pid = 0;
    io_printf("[СЕРВЕР ] клиент %s #%d отключился — его фазы пропускаются\n",
              role == ROLE_TANK ? "tank" : "gun", id);
}

/* ------------------------------------------------------------------ */
/* Control protocol (text lines in note)                              */
/* ------------------------------------------------------------------ */

static void ctl_reply(int idx, const char *text)
{
    Msg m;
    memset(&m, 0, sizeof(m));
    m.phase = PH_REPLY;
    m.ack = g_ctl_rseq[idx]; /* acks the command being answered */
    m.seq = ++g_ctl_sseq[idx];
    m.pid = getpid();
    snprintf(m.note, sizeof(m.note), "%s", text);
    snprintf(g_ctl_cached[idx], sizeof(g_ctl_cached[idx]), "%s", text);
    send_times(&g_ctl_addr[idx], &m, 2);
}

static void cmd_list(int idx)
{
    char line[512];
    int off = snprintf(line, sizeof(line), "подключено: ");
    for (int i = 0; i < g_st->tank_count; ++i)
        off += snprintf(line + off, sizeof(line) - (size_t)off, "танк#%d:%s ",
                        i + 1, g_tank_slot[i].on ? "on" : "off");
    for (int i = 0; i < g_st->gun_count; ++i)
        off += snprintf(line + off, sizeof(line) - (size_t)off, "орудие#%d:%s ",
                        i + 1, g_gun_slot[i].on ? "on" : "off");
    snprintf(line + off, sizeof(line) - (size_t)off,
             "| мониторов: %d | контролей: %d | такт %lld\n",
             g_mon_count, g_ctl_count, g_st->tick);
    ctl_reply(idx, line);
}

/* Disconnects every monitor (monitors are anonymous). */
static void kick_monitors(void)
{
    Msg m;
    memset(&m, 0, sizeof(m));
    m.phase = PH_KICK;
    m.pid = getpid();
    snprintf(m.note, sizeof(m.note), "все мониторы отключены оператором");
    for (int i = 0; i < g_mon_count; ++i)
        send_times(&g_mon_addr[i], &m, 3);
    io_printf("[СЕРВЕР ] все мониторы отключены оператором\n");
    g_mon_count = 0;
}

static void handle_ctl_command(int idx, char *line)
{
    char arg1[32] = {0}, arg2[32] = {0};
    int n = sscanf(line, "%31s %31s", arg1, arg2);
    if (n <= 0)
        return;
    if (!strcmp(arg1, "list"))
        cmd_list(idx);
    else if (!strcmp(arg1, "kick") && n >= 2)
    {
        char role;
        int id = 0;
        if (!strcmp(arg2, "monitor"))
        {
            kick_monitors();
            ctl_reply(idx, "все мониторы отключены\n");
        }
        else if (sscanf(line, "%*s %31s %d", arg2, &id) >= 2 &&
                 (role = arg2[0]) && (role == 't' || role == 'g' || !strcmp(arg2, "tank") || !strcmp(arg2, "gun")))
        {
            char r = (arg2[0] == 't') ? ROLE_TANK : ROLE_GUN;
            if (!entity_connected(r, id))
                ctl_reply(idx, "клиент не подключён\n");
            else
            {
                kick_entity(r, id, "отключён оператором");
                char rep[128];
                snprintf(rep, sizeof(rep), "клиент %s #%d отключён\n",
                         r == ROLE_TANK ? "tank" : "gun", id);
                ctl_reply(idx, rep);
            }
        }
        else
            ctl_reply(idx, "использование: kick tank|gun N | kick monitor\n");
    }
    else if (!strcmp(arg1, "stop"))
    {
        ctl_reply(idx, "сервер завершает работу\n");
        io_printf("[СЕРВЕР ] команда stop от оператора\n");
        g_st->reason = REASON_INTERRUPTED;
        g_st->stop = 1;
    }
    else if (!strcmp(arg1, "help"))
        ctl_reply(idx,
                  "команды:\n"
                  "  list                — кто подключён\n"
                  "  kick tank N         — отключить танк #N\n"
                  "  kick gun N          — отключить орудие #N\n"
                  "  kick monitor        — отключить все мониторы\n"
                  "  stop                — завершить работу сервера\n"
                  "  help                — эта справка\n");
    else
        ctl_reply(idx, "неизвестная команда (help — справка)\n");
}

/* ------------------------------------------------------------------ */
/* Attach handling                                                    */
/* ------------------------------------------------------------------ */

static void handle_attach(const Msg *m, const struct sockaddr_in *from)
{
    char role = m->role;

    if (role == ROLE_MONITOR)
    {
        int idx = mon_by_addr(from);
        if (idx >= 0)
        {
            Msg snap;
            fill_mon(&snap);
            snap.seq = ++g_mon_sseq[idx];
            send_times(from, &snap, 2);
            return;
        }
        if (g_mon_count >= MAX_MON)
            return;
        idx = g_mon_count++;
        g_mon_addr[idx] = *from;
        g_mon_sseq[idx] = 0;
        io_printf("[СЕРВЕР ] подключён монитор (%s:%d), всего мониторов: %d\n",
                  inet_ntoa(from->sin_addr), ntohs(from->sin_port), g_mon_count);
        Msg snap;
        fill_mon(&snap);
        snap.seq = ++g_mon_sseq[idx];
        send_times(from, &snap, 2);
        return;
    }

    if (role == ROLE_CONTROL)
    {
        int idx = ctl_by_addr(from);
        if (idx < 0)
        {
            if (g_ctl_count >= MAX_CTL)
                return;
            idx = g_ctl_count++;
            g_ctl_addr[idx] = *from;
            g_ctl_len[idx] = 0;
            g_ctl_rseq[idx] = 0;
            g_ctl_sseq[idx] = 0;
            io_printf("[СЕРВЕР ] подключён контроль-клиент (%s:%d)\n",
                      inet_ntoa(from->sin_addr), ntohs(from->sin_port));
        }
        ctl_reply(idx, "управление сервером (help — справка)\n");
        return;
    }

    if (role != ROLE_TANK && role != ROLE_GUN)
        return;

    Slot *slot = slot_of(role, m->id);
    if (!slot)
    {
        Msg k;
        memset(&k, 0, sizeof(k));
        k.phase = PH_KICK;
        k.id = m->id;
        snprintf(k.note, sizeof(k.note),
                 "неверный id (сервер ждёт %s 1..%d)",
                 role == ROLE_TANK ? "танки" : "орудия",
                 role == ROLE_TANK ? g_st->tank_count : g_st->gun_count);
        send_times(from, &k, 2);
        io_printf("[СЕРВЕР ] отклонено подключение: %s #%d (%s)\n",
                  role == ROLE_TANK ? "танк" : "орудие", m->id, k.note);
        return;
    }
    if (slot->on)
    {
        if (same_addr(&slot->addr, from) && m->seq == slot->rseq)
        {
            Msg w;
            memset(&w, 0, sizeof(w));
            w.phase = PH_WELCOME;
            w.pid = getpid();
            w.seed = g_st->seed;
            w.tick = g_st->tick;
            w.seq = slot->sseq;
            send_times(from, &w, 2);
            return;
        }
        Msg k;
        memset(&k, 0, sizeof(k));
        k.phase = PH_KICK;
        k.id = m->id;
        snprintf(k.note, sizeof(k.note), "идентификатор уже занят");
        send_times(from, &k, 2);
        io_printf("[СЕРВЕР ] отклонено подключение: %s #%d (дубль)\n",
                  role == ROLE_TANK ? "танк" : "орудие", m->id);
        return;
    }

    /* Bind the slot to the new address */
    slot->on = 1;
    slot->addr = *from;
    slot->pid = m->pid;
    slot->rseq = m->seq;
    slot->sseq = 0;
    int cnt = attached_count();
    int total = g_st->tank_count + g_st->gun_count;
    io_printf("[СЕРВЕР ] подключён %s #%d (pid %d) — %d/%d\n",
              role == ROLE_TANK ? "танк" : "орудие", m->id, (int)m->pid,
              cnt, total);
    if (cnt == total)
        io_printf("[СЕРВЕР ] все сущности подключены, запуск тактов\n");

    Msg w;
    memset(&w, 0, sizeof(w));
    w.phase = PH_WELCOME;
    w.pid = getpid();
    w.seed = g_st->seed;
    w.tick = g_st->tick;
    w.seq = ++slot->sseq;
    send_times(from, &w, 2);
}

/* One control command datagram (text accumulated into lines). */
static void service_control(int idx, const Msg *m)
{
    /* Duplicate command (reply lost): resend the cached answer */
    if (m->seq == g_ctl_rseq[idx] && g_ctl_cached[idx][0])
    {
        Msg r;
        memset(&r, 0, sizeof(r));
        r.phase = PH_REPLY;
        r.ack = m->seq;
        r.seq = ++g_ctl_sseq[idx];
        snprintf(r.note, sizeof(r.note), "%s", g_ctl_cached[idx]);
        send_times(&g_ctl_addr[idx], &r, 2);
        return;
    }
    g_ctl_rseq[idx] = m->seq;

    char *buf = g_ctl_buf[idx];
    size_t avail = sizeof(g_ctl_buf[0]) - 1 - g_ctl_len[idx];
    size_t add = strlen(m->note);
    if (add > avail)
        add = avail;
    memcpy(buf + g_ctl_len[idx], m->note, add);
    g_ctl_len[idx] += add;
    buf[g_ctl_len[idx]] = 0;

    char *start = buf;
    char *nl;
    while ((nl = strchr(start, '\n')) != NULL)
    {
        *nl = 0;
        handle_ctl_command(idx, start);
        start = nl + 1;
    }
    size_t rest = strlen(start);
    memmove(buf, start, rest + 1);
    g_ctl_len[idx] = rest;
}

/*
 * Entry point for every datagram that is not consumed by an active phase
 * wait: attaches, control commands and stray traffic.
 */
static void dispatch(const Msg *m, const struct sockaddr_in *from)
{
    if (m->phase == PH_ATTACH)
        handle_attach(m, from);
    else if (m->phase == PH_CMD)
    {
        int idx = ctl_by_addr(from);
        if (idx >= 0)
            service_control(idx, m);
    }
}

/* ------------------------------------------------------------------ */
/* Passive service (waiting for entities / between ticks)             */
/* ------------------------------------------------------------------ */

/* Drains the socket for up to timeout_ms, dispatching what arrives. */
static void service_passive(int timeout_ms)
{
    long long deadline = now_ms() + timeout_ms;
    int first = 1;
    for (;;)
    {
        int left = first ? timeout_ms : (int)(deadline - now_ms());
        first = 0;
        if (left < 0)
            left = 0;
        Msg m;
        struct sockaddr_in from;
        int r = udp_recv_from(g_sock, &m, &from, left);
        if (r <= 0)
            return;
        dispatch(&m, &from);
        if (sig_stop_requested() || g_st->stop)
            return;
    }
}

/* ------------------------------------------------------------------ */
/* Tick machine                                                       */
/* ------------------------------------------------------------------ */

/* Verifies that no live tank except ignore_id occupies the cell. */
static int cell_occupied(const SharedState *st, int x, int y, int ignore_id)
{
    for (int i = 0; i < st->tank_count; ++i)
    {
        const Tank *t = &st->tanks[i];
        if (t->alive && t->id != ignore_id && t->x == x && t->y == y)
            return 1;
    }
    return 0;
}

/*
 * Runs one phase over UDP
 */
static int run_phase(int phase, char role)
{
    int n = (role == ROLE_TANK) ? g_st->tank_count : g_st->gun_count;
    Slot *slots = (role == ROLE_TANK) ? g_tank_slot : g_gun_slot;

    Msg ctx[64]; /* Per-entity context (retransmitted as is) */
    long long sent_ms[64];
    char replied[64];
    int pending = 0;
    long long phase_start = now_ms();

    for (int i = 0; i < n; ++i)
    {
        replied[i] = 0;
        sent_ms[i] = 0;
        if (!slots[i].on)
            continue;
        fill_ctx(&ctx[i], phase, role, i + 1);
        ctx[i].seq = ++slots[i].sseq;
        udp_send_to(g_sock, &slots[i].addr, &ctx[i]);
        sent_ms[i] = now_ms();
        pending++;
    }

    while (pending > 0 && !sig_stop_requested() && !g_st->stop)
    {
        /* Retransmit the contexts whose RTO has expired */
        for (int i = 0; i < n; ++i)
        {
            if (slots[i].on && !replied[i] &&
                now_ms() - sent_ms[i] >= UDP_RTO_MS)
            {
                udp_send_to(g_sock, &slots[i].addr, &ctx[i]);
                sent_ms[i] = now_ms();
            }
        }

        /* 100 ms slices: the RTO retransmit stays accurate and SIGINT
         * stays responsive, while the grace period is checked on time */
        Msg m;
        struct sockaddr_in from;
        int r = udp_recv_from(g_sock, &m, &from, 100);
        if (r < 0)
            continue;
        if (r == 0)
        {
            if (now_ms() - phase_start >= 5000)
            {
                for (int i = 0; i < n; ++i)
                    if (slots[i].on && !replied[i])
                    {
                        io_printf("[СЕРВЕР ] %s #%d не отвечает 5 с — "
                                  "фаза продолжается без него\n",
                                  role == ROLE_TANK ? "танк" : "орудие", i + 1);
                        detach_entity(role, i + 1);
                        replied[i] = 1;
                        pending--;
                    }
            }
            continue;
        }
        Slot *s = slot_by_addr(role, &from);
        if (s && m.phase == phase && m.tick == g_st->tick)
        {
            int i = (int)(s - slots);
            if (m.seq == s->rseq)
                continue;
            s->rseq = m.seq;
            udp_send_ack(g_sock, &from, m.seq);
            if (replied[i])
                continue;
            replied[i] = 1;
            pending--;

            int id = i + 1;
            if (phase == PH_MOVE && role == ROLE_TANK)
            {
                Tank *t = &g_st->tanks[id - 1];
                if (t->alive)
                {
                    int nx = t->x + m.ax;
                    int ny = t->y + m.ay;
                    int ok = (m.ax == 0 && m.ay == 0) ||
                             (field_is_passable(&g_st->field, nx, ny) &&
                              !cell_occupied(g_st, nx, ny, t->id));
                    if (ok)
                        tank_apply_step(g_st, id - 1, m.ax, m.ay);
                    else
                        io_printf("[СЕРВЕР ] шаг танка #%d в (%d,%d) отклонён: "
                                  "клетка недоступна — танк остаётся\n",
                                  t->id, nx, ny);
                }
            }
            else if (phase == PH_OBSERVE)
            {
                gun_observe_update(g_st, id - 1,
                                   m.gun.has_target, m.gun.target_id,
                                   m.gun.last_x, m.gun.last_y,
                                   m.gun.prev_x, m.gun.prev_y);
            }
            else if (phase == PH_FIRE)
            {
                if (g_st->tick >= g_st->guns[id - 1].next_fire)
                    gun_apply_fire(g_st, id - 1, m.ax, m.ay);
            }
            continue;
        }
        if (m.phase != PH_ACK)
            dispatch(&m, &from);
    }

    if (sig_stop_requested())
        g_st->reason = REASON_INTERRUPTED;
    return (g_st->reason == REASON_INTERRUPTED || g_st->stop) ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* Output helpers (banner and final report)                           */
/* ------------------------------------------------------------------ */

static void srv_banner(void)
{
    io_printf("=== Симуляция (UDP, порт %d) ===\n", g_port);
    io_printf("Поле: %dx%d, танков: %d, орудий: %d, max_ticks: %lld\n",
              g_st->field.w, g_st->field.h,
              g_st->tank_count, g_st->gun_count, g_st->max_ticks);
}

static void srv_results(void)
{
    stats_print(&g_st->stats);

    io_printf("\nОрудия:\n");
    for (int i = 0; i < g_st->gun_count; ++i)
    {
        const Oreshnik *g = &g_st->guns[i];
        io_printf("  #%d (%d,%d): выстрелов %lld, попаданий %lld, промахов %lld, остаток патронов %d\n",
                  g->id, g->x, g->y, g->shots_fired, g->hits_direct,
                  g->misses, g->ammo);
    }

    io_printf("Танки:\n");
    for (int i = 0; i < g_st->tank_count; ++i)
    {
        const Tank *t = &g_st->tanks[i];
        io_printf("  #%d: %s, hp %d/%d, шагов %lld, попаданий по нему %lld\n",
                  t->id, t->alive ? "ВЫЖИЛ" : "УНИЧТОЖЕН",
                  t->hp, t->max_hp, t->moved_cells, t->shots_received);
    }

    io_printf("\nПричина завершения: %s\n", sim_reason_text(g_st->reason));
}

/* ------------------------------------------------------------------ */
/* Shutdown: tell every client (UDP: several times - no guarantee)    */
/* ------------------------------------------------------------------ */

static void shutdown_all(void)
{
    Msg m;
    fill_mon(&m);
    m.stop = 1;
    m.reason = g_st->reason;
    snprintf(m.note, sizeof(m.note), "%s", sim_reason_text(g_st->reason));

    for (int i = 0; i < g_st->tank_count; ++i)
        if (g_tank_slot[i].on)
            send_times(&g_tank_slot[i].addr, &m, 3);
    for (int i = 0; i < g_st->gun_count; ++i)
        if (g_gun_slot[i].on)
            send_times(&g_gun_slot[i].addr, &m, 3);
    for (int i = 0; i < g_mon_count; ++i)
        send_times(&g_mon_addr[i], &m, 3);
    for (int i = 0; i < g_ctl_count; ++i)
    {
        Msg r;
        memset(&r, 0, sizeof(r));
        r.phase = PH_REPLY;
        r.ack = g_ctl_rseq[i];
        r.seq = ++g_ctl_sseq[i];
        snprintf(r.note, sizeof(r.note), "сервер завершил работу\n");
        send_times(&g_ctl_addr[i], &r, 3);
    }

    srv_delay(300);
    if (g_sock >= 0)
    {
        close(g_sock);
        g_sock = -1;
    }
}

/* ------------------------------------------------------------------ */
/* main                                                               */
/* ------------------------------------------------------------------ */

static int find_port(int argc, char **argv)
{
    for (int i = 1; i + 1 < argc; ++i)
        if (!strcmp(argv[i], "--port"))
            return atoi(argv[i + 1]);
    return DEFAULT_PORT;
}

int main(int argc, char **argv)
{
    io_init(STDOUT_FILENO);
    if (sig_install() != 0)
    {
        io_printf("Не удалось установить обработчики сигналов\n");
        return 1;
    }

    SimConfig cfg;
    cfg_defaults(&cfg);
    int rc = cfg_load(&cfg, argc, argv);
    if (rc == 1)
    {
        cfg_usage(argv[0]);
        io_printf("  --port N                 UDP-порт сервера (7777)\n");
        return 0;
    }
    if (rc != 0)
        return 1;
    g_port = find_port(argc, argv);
    if (g_port <= 0 || g_port > 65535)
    {
        io_printf("Некорректный порт: %d\n", g_port);
        return 1;
    }

    if (cfg.log_path[0])
    {
        if (log_open(cfg.log_path) < 0)
            io_printf("Не удалось открыть лог-файл: %s\n", cfg.log_path);
        else
            io_set_mirror(log_fd());
    }

    g_st = (SharedState *)calloc(1, sizeof(SharedState));
    if (!g_st || state_build(g_st, &cfg) != STATUS_OK)
    {
        io_printf("Ошибка построения начального состояния\n");
        free(g_st);
        log_close();
        return 1;
    }

    g_sock = udp_bind(g_port);
    if (g_sock < 0)
    {
        io_printf("Не удалось занять порт %d (уже используется?)\n", g_port);
        free(g_st);
        log_close();
        return 1;
    }

    srv_banner();

    /* Wait until every expected entity has attached. Monitors and
     * control clients are accepted during the wait as well. */
    int expected = g_st->tank_count + g_st->gun_count;
    io_printf("Ожидание подключения %d клиентов-сущностей "
              "(tank_client/gun_client)...\n",
              expected);
    while (attached_count() < expected && !sig_stop_requested() && !g_st->stop)
        service_passive(1000);

    if (sig_stop_requested())
        g_st->reason = REASON_INTERRUPTED;

    if (g_st->reason == REASON_RUNNING)
    {
        long long tick = 0;
        while (g_st->tank_count + g_st->gun_count > 0)
        {
            if (sig_stop_requested())
            {
                g_st->reason = REASON_INTERRUPTED;
                break;
            }
            g_st->tick = tick;
            io_printf("\n=== Такт %lld ===\n", tick);
            if (g_st->verbose_field)
            {
                char buf[4096];
                field_print(&g_st->field, buf, sizeof(buf));
                io_printf("[FIELD ] состояние поля на такт %lld:\n%s", tick, buf);
            }
            srv_delay(g_st->delay_ms);

            if (run_phase(PH_MOVE, ROLE_TANK) != 0 ||
                run_phase(PH_OBSERVE, ROLE_GUN) != 0 ||
                run_phase(PH_FIRE, ROLE_GUN) != 0)
                break;

            for (int i = 0; i < MAX_PROJECTILES; ++i)
                if (g_st->projectiles[i].alive &&
                    g_st->projectiles[i].impact_time <= g_st->tick)
                    proj_apply_impact(g_st, i);

            int r = sim_check_termination(g_st);
            if (r != REASON_RUNNING)
            {
                g_st->reason = r;
                break;
            }

            mon_push(0);
            service_passive(0);
            tick++;
        }
        if (g_st->reason == REASON_RUNNING)
        {
            int r = sim_check_termination(g_st);
            g_st->reason = (r == REASON_RUNNING) ? REASON_MAX_TICKS : r;
        }
        g_st->stats.ticks_simulated = g_st->tick;
        io_printf("\n=== Симуляция завершена: %s ===\n",
                  sim_reason_text(g_st->reason));
        mon_push(1);
    }

    shutdown_all();
    srv_results();

    free(g_st);
    g_st = NULL;
    log_close();
    return 0;
}
