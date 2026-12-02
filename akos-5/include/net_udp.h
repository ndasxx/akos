#ifndef NET_UDP_H
#define NET_UDP_H

/**
 * \file net_udp.h
 * \brief UDP helpers: datagram send/receive and stop-and-wait reliability.
 */

#include <netinet/in.h>
#include "proto.h"

/** \brief Create a server socket bound to INADDR_ANY:port (-1 on error) */
int udp_bind(int port);

/** \brief Create a client socket (unbound, OS picks the port) */
int udp_socket(void);

/** \brief Send one Msg as a single datagram (0 ok, -1 error) */
int udp_send_to(int fd, const struct sockaddr_in *to, const Msg *m);

/**
 * \brief Wait for any datagram up to timeout_ms.
 * \return 1 — a datagram was stored into *m and *from; 0 — timeout; -1 — error
 */
int udp_recv_from(int fd, Msg *m, struct sockaddr_in *from, int timeout_ms);

/** \brief Send PH_ACK confirming `seq` to the given address */
int udp_send_ack(int fd, const struct sockaddr_in *to, unsigned int seq);

/**
 * \brief Stop-and-wait: send *m and retransmit every UDP_RTO_MS until the
 *        matching ACK arrives, at most UDP_MAX_RETRIES times.
 * \return 0 - acked, -1 - peer silent (message may still arrive later)
 */
int udp_wait_ack(int fd, const struct sockaddr_in *to, Msg *m);

/** \brief Compare two socket addresses */
int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b);

/** \brief Sleep ms milliseconds */
void sleep_ms(int ms);

/** \brief Monotonic clock in milliseconds (CLOCK_MONOTONIC) */
long long now_ms(void);

#endif /* NET_UDP_H */
