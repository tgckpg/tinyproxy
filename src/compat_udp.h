#ifndef TINYPROXY_COMPAT_UDP_H
#define TINYPROXY_COMPAT_UDP_H

#include "compat.h"
#include <event2/util.h>
#include <stdbool.h>
#include <stddef.h>
#ifdef _WIN32
#include <mswsock.h>
#endif

/* Immutable after listener setup. Winsock extension pointers are provider-specific. */
struct udp_pktinfo {
	int family;
#ifdef _WIN32
	LPFN_WSARECVMSG recv_msg;
#endif
};

/* AF_UNSPEC lets the socket select the source. Keep the interface for
 * scoped IPv6 and for IPv4 source selection on Winsock. */
struct udp_reply_addr {
	int family;
	union {
		struct in_addr v4;
		struct in6_addr v6;
	} ip;
	unsigned int ifindex;
};

bool udp_reply_addr_equal(const struct udp_reply_addr *a, const struct udp_reply_addr *b);
int compat_udp_init(evutil_socket_t fd, const struct sockaddr_storage *listen_addr,
	struct udp_pktinfo *info);
ssize_t compat_udp_recv(evutil_socket_t fd, const struct udp_pktinfo *info,
	void *buf, size_t len, struct sockaddr_storage *peer, socklen_t *peer_len,
	struct udp_reply_addr *reply);
ssize_t compat_udp_send(evutil_socket_t fd, const struct udp_reply_addr *reply,
	const void *buf, size_t len, const struct sockaddr *peer, socklen_t peer_len);

#endif
