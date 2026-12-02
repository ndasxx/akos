#ifndef PROTO_H
#define PROTO_H

/**
 * \file proto.h
 * \brief UDP datagram protocol of task #5 (client-server interaction).
 *
 * The transport is UDP: one fixed-size Msg per datagram — the protocol
 * preserves message boundaries, so there is no stream reassembly like in
 * the TCP version. UDP, however, does not guarantee delivery, order or
 * uniqueness, so reliability is built on top of it, at the application
 * level:
 *   - every message carries a sender sequence number (seq);
 *   - every message is acknowledged (PH_ACK carries the seq being acked);
 *   - the sender retransmits until the ACK arrives (stop-and-wait with a
 *     retransmission timeout); duplicates are detected by seq and acked
 *     again but not processed twice.
 *
 * Roles. The very first datagram a client sends is PH_ATTACH with the
 * role selector in the field `role` ('T' tank, 'G' gun, 'M' monitor,
 * 'C' control). There are no connections in UDP: the server learns the
 * client's address from recvfrom() and keeps it in its slot table; a
 * "client" for the server is (role, id, address). When a client
 * restarts its address may change, so a re-attached entity simply
 * rebinds its slot.
 *
 * Entity protocol (tanks and guns): PH_ATTACH -> PH_WELCOME (base seed,
 * current tick), then every tick the server sends the phase context
 * (PH_MOVE / PH_OBSERVE / PH_FIRE) and the client replies with its
 * decision. The server is the sole owner of the authoritative state: a
 * client only *proposes* a move or an aim point, the server validates
 * and applies it.
 */

#include <sys/types.h>
#include "state.h"

/** \brief Server default UDP port (overridden by --port) */
#define DEFAULT_PORT 7777

/**
 * \brief Message phases
 */
enum
{
    PH_ATTACH = 0, /**< Entity -> server: "I am here" (role, id, pid) */
    PH_WELCOME,    /**< Server -> entity: attach accepted (seed, tick) */
    PH_MOVE,       /**< Server -> tank: move context; tank -> server: chosen step */
    PH_OBSERVE,    /**< Server -> gun: observation context; gun -> server: new observation state */
    PH_FIRE,       /**< Server -> gun: firing context; gun -> server: chosen aim point */
    PH_KICK,       /**< Server -> client: the client is being disconnected (kick / duplicate id) */
    PH_STOP,       /**< Server -> anyone: the application is terminating */
    PH_MON,        /**< Server -> monitor: full integrated snapshot of the tick */
    PH_CMD,        /**< Control -> server: operator command (text in note) */
    PH_REPLY,      /**< Server -> control: reply text (ack = seq of the command) */
    PH_ACK         /**< Any -> any: delivery confirmation (ack = seq of the confirmed message) */
};

/** \brief Role selector - carried in the `role` field of PH_ATTACH */
#define ROLE_TANK 'T'
#define ROLE_GUN 'G'
#define ROLE_MONITOR 'M'
#define ROLE_CONTROL 'C'

/** \brief Retransmission timeout for a non-acked datagram, ms */
#define UDP_RTO_MS 300

/** \brief How many retransmissions stop-and-wait makes before giving up */
#define UDP_MAX_RETRIES 8

/**
 * \brief Fixed-size message - exactly one UDP datagram
 *
 * The whole structure is always sent as a single datagram: simplicity
 * wins over the extra bytes. The structure contains no pointers, so it
 * can be sent byte-by-byte across machines with different architectures
 * (all fields are ints).
 */
typedef struct
{
    int phase;         /**< Message phase (see enum above) */
    char role;         /**< PH_ATTACH: role selector; otherwise unused */
    char pad[3];       /**< Alignment to keep the layout stable */
    unsigned int seq;  /**< Sender sequence number of this message */
    unsigned int ack;  /**< PH_ACK: seq of the message being confirmed */
    int id;            /**< Entity ID (1-based); 0 for monitors */
    pid_t pid;         /**< Attach: client PID; replies: server PID */
    int stop;          /**< Non-zero: the recipient must finish */
    long long tick;    /**< Current model tick */
    unsigned int seed; /**< Base PRNG seed (for a reproducible client RNG) */

    ShmField field;        /**< Snapshot of the field */
    Tank tanks[MAX_TANKS]; /**< Snapshot of all tanks */
    int tank_count;        /**< Number of tanks in the snapshot */

    Oreshnik gun;                            /**< Gun context (for PH_OBSERVE / PH_FIRE) */
    Oreshnik guns[MAX_GUNS];                 /**< All guns (for PH_MON snapshots) */
    int gun_count;                           /**< Number of guns */
    Projectile projectiles[MAX_PROJECTILES]; /**< Projectiles in flight (PH_MON) */

    SimStats stats; /**< Aggregated statistics (PH_MON) */
    int ax, ay;     /**< MOVE: chosen step (dx, dy); FIRE: aim point */
    int reason;     /**< Termination reason code (PH_MON / PH_STOP) */
    char note[512]; /**< Human-readable note (kick/stop reason, control text) */
} Msg;

#endif /* PROTO_H */
