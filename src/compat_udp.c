/* Expose in6_pktinfo on glibc and RFC 3542 control messages on Darwin. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(__APPLE_USE_RFC_3542)
#define __APPLE_USE_RFC_3542
#endif
#include "compat_udp.h"
#include <string.h>

#ifdef _WIN32
typedef WSACMSGHDR udp_cmsg;
#define UDP_SPACE WSA_CMSG_SPACE
#define UDP_LEN WSA_CMSG_LEN
#define UDP_DATA WSA_CMSG_DATA
#define UDP_FIRST WSA_CMSG_FIRSTHDR
#define UDP_NEXT WSA_CMSG_NXTHDR
#else
#include <sys/uio.h>
typedef struct cmsghdr udp_cmsg;
#define UDP_SPACE CMSG_SPACE
#define UDP_LEN CMSG_LEN
#define UDP_DATA CMSG_DATA
#define UDP_FIRST CMSG_FIRSTHDR
#define UDP_NEXT CMSG_NXTHDR
#endif

#ifdef __FreeBSD__
#define UDP_RECV4 IP_RECVDSTADDR
#define UDP_SEND4 IP_SENDSRCADDR
typedef struct in_addr udp_pkt4;
#else
#define UDP_RECV4 IP_PKTINFO
#define UDP_SEND4 IP_PKTINFO
typedef struct in_pktinfo udp_pkt4;
#endif

union udp_control {
	udp_cmsg align;
	unsigned char bytes[UDP_SPACE(sizeof(struct in6_pktinfo)) + UDP_SPACE(sizeof(udp_pkt4))];
};

bool udp_reply_addr_equal(const struct udp_reply_addr *a, const struct udp_reply_addr *b)
{
	if (a->family != b->family) {
		return false;
	}
	if (a->family == AF_INET) {
		return a->ip.v4.s_addr == b->ip.v4.s_addr && a->ifindex == b->ifindex;
	}
	if (a->family == AF_INET6) {
		return a->ifindex == b->ifindex &&
			memcmp(&a->ip.v6, &b->ip.v6, sizeof(a->ip.v6)) == 0;
	}
	return true;
}

int compat_udp_init(evutil_socket_t fd, const struct sockaddr_storage *addr,
	struct udp_pktinfo *info)
{
	int level, opt, one = 1;

	memset(info, 0, sizeof(*info));
	if (addr->ss_family == AF_INET &&
	    ((const struct sockaddr_in *)addr)->sin_addr.s_addr == INADDR_ANY) {
		level = IPPROTO_IP;
		opt = UDP_RECV4;
	} else if (addr->ss_family == AF_INET6 &&
	    IN6_IS_ADDR_UNSPECIFIED(&((const struct sockaddr_in6 *)addr)->sin6_addr)) {
		level = IPPROTO_IPV6;
#ifdef _WIN32
		opt = IPV6_PKTINFO;
#else
		opt = IPV6_RECVPKTINFO;
#endif
	} else {
		return 0;
	}

#ifdef _WIN32
	GUID id = WSAID_WSARECVMSG;
	DWORD bytes;
	if (WSAIoctl(fd, SIO_GET_EXTENSION_FUNCTION_POINTER, &id, sizeof(id),
	    &info->recv_msg, sizeof(info->recv_msg), &bytes, NULL, NULL) == SOCKET_ERROR) {
		return -WSAGetLastError();
	}
#endif
	if (setsockopt(fd, level, opt, compat_setsockopt_optval(&one), sizeof(one)) < 0) {
		return -EVUTIL_SOCKET_ERROR();
	}
	info->family = addr->ss_family;
	return 0;
}

static bool read_pktinfo(const udp_cmsg *cm, int family, struct udp_reply_addr *reply)
{
	if (family == AF_INET && cm->cmsg_level == IPPROTO_IP &&
	    cm->cmsg_type == UDP_RECV4 && cm->cmsg_len >= UDP_LEN(sizeof(udp_pkt4))) {
		udp_pkt4 pi;
		memcpy(&pi, UDP_DATA(cm), sizeof(pi));
#if defined(__linux__)
		/* The header destination can be a broadcast or multicast address. */
		reply->ip.v4 = pi.ipi_spec_dst;
#elif defined(__FreeBSD__)
		reply->ip.v4 = pi;
#else
		reply->ip.v4 = pi.ipi_addr;
#endif
		/* Some stacks only supply the IP header destination. */
		uint32_t addr = ntohl(reply->ip.v4.s_addr);
		if (addr == INADDR_BROADCAST || IN_MULTICAST(addr)) {
			return true;
		}
#ifdef _WIN32
		reply->ifindex = pi.ipi_ifindex;
#endif
		reply->family = AF_INET;
		return true;
	}

	if (family == AF_INET6 && cm->cmsg_level == IPPROTO_IPV6 &&
	    cm->cmsg_type == IPV6_PKTINFO && cm->cmsg_len >= UDP_LEN(sizeof(struct in6_pktinfo))) {
		struct in6_pktinfo pi;
		memcpy(&pi, UDP_DATA(cm), sizeof(pi));
		if (!IN6_IS_ADDR_MULTICAST(&pi.ipi6_addr)) {
			reply->family = AF_INET6;
			reply->ip.v6 = pi.ipi6_addr;
			if (IN6_IS_ADDR_LINKLOCAL(&pi.ipi6_addr)) {
				reply->ifindex = pi.ipi6_ifindex;
			}
		}
		return true;
	}
	return false;
}

ssize_t compat_udp_recv(evutil_socket_t fd, const struct udp_pktinfo *info,
	void *buf, size_t len, struct sockaddr_storage *peer, socklen_t *peer_len,
	struct udp_reply_addr *reply)
{
	memset(reply, 0, sizeof(*reply));
	if (info->family == AF_UNSPEC) {
		return recvfrom(fd, (char *)buf, compat_send_len(len), 0,
			(struct sockaddr *)peer, peer_len);
	}

	union udp_control control;
#ifdef _WIN32
	WSABUF iov = { .len = (ULONG)len, .buf = buf };
	WSAMSG msg = {
		.name = (struct sockaddr *)peer, .namelen = *peer_len,
		.lpBuffers = &iov, .dwBufferCount = 1,
		.Control = { .len = sizeof(control.bytes), .buf = (char *)control.bytes },
	};
	DWORD n;
	if (info->recv_msg(fd, &msg, &n, NULL, NULL) == SOCKET_ERROR) {
		return -1;
	}
	*peer_len = msg.namelen;
	int flags = msg.dwFlags;
#else
	struct iovec iov = { .iov_base = buf, .iov_len = len };
	struct msghdr msg = {
		.msg_name = peer, .msg_namelen = *peer_len,
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
	};
	ssize_t n = recvmsg(fd, &msg, 0);
	if (n < 0) {
		return -1;
	}
	*peer_len = msg.msg_namelen;
	int flags = msg.msg_flags;
#endif

#if defined(MSG_BCAST) && defined(MSG_MCAST)
	/* Use normal source selection for broadcast and multicast traffic. */
	if (flags & (MSG_BCAST | MSG_MCAST)) {
		return n;
	}
#endif
	if (!(flags & MSG_CTRUNC)) {
		for (udp_cmsg *cm = UDP_FIRST(&msg); cm; cm = UDP_NEXT(&msg, cm)) {
			if (read_pktinfo(cm, info->family, reply)) {
				return n;
			}
		}
	}
	/* Never guess the local address for a wildcard unicast request. */
#ifdef _WIN32
	WSASetLastError(WSAEMSGSIZE);
#else
	errno = (flags & MSG_CTRUNC) ? EMSGSIZE : EIO;
#endif
	return -1;
}

static size_t write_pktinfo(udp_cmsg *cm, const struct udp_reply_addr *reply)
{
	if (reply->family == AF_INET) {
		udp_pkt4 pi = {0};
#if defined(_WIN32)
		pi.ipi_addr = reply->ip.v4;
#elif defined(__FreeBSD__)
		pi = reply->ip.v4;
#else
		pi.ipi_spec_dst = reply->ip.v4;
#endif
		cm->cmsg_level = IPPROTO_IP;
		cm->cmsg_type = UDP_SEND4;
		cm->cmsg_len = UDP_LEN(sizeof(pi));
		memcpy(UDP_DATA(cm), &pi, sizeof(pi));
		return UDP_SPACE(sizeof(pi));
	}

	struct in6_pktinfo pi = {0};
	pi.ipi6_addr = reply->ip.v6;
	pi.ipi6_ifindex = reply->ifindex;
	cm->cmsg_level = IPPROTO_IPV6;
	cm->cmsg_type = IPV6_PKTINFO;
	cm->cmsg_len = UDP_LEN(sizeof(pi));
	memcpy(UDP_DATA(cm), &pi, sizeof(pi));
	return UDP_SPACE(sizeof(pi));
}

ssize_t compat_udp_send(evutil_socket_t fd, const struct udp_reply_addr *reply,
	const void *buf, size_t len, const struct sockaddr *peer, socklen_t peer_len)
{
	if (reply->family == AF_UNSPEC) {
		return sendto(fd, compat_send_buf(buf), compat_send_len(len), 0, peer, peer_len);
	}

	union udp_control control = {0};
	size_t size = write_pktinfo((udp_cmsg *)control.bytes, reply);
#ifdef _WIN32
	WSABUF iov = { .len = (ULONG)len, .buf = (char *)buf };
	WSAMSG msg = {
		.name = (struct sockaddr *)peer, .namelen = peer_len,
		.lpBuffers = &iov, .dwBufferCount = 1,
		.Control = { .len = (ULONG)size, .buf = (char *)control.bytes },
	};
	DWORD n;
	if (WSASendMsg(fd, &msg, 0, &n, NULL, NULL) == SOCKET_ERROR) {
		int err = WSAGetLastError();

		/* Let routing choose the interface first. If Winsock rejects the
		 * source or route, retry once with the receiving interface. Keep
		 * the source address and listener port on both attempts. */
		if (reply->family != AF_INET || !reply->ifindex ||
		    (err != WSAEADDRNOTAVAIL && err != WSAEINVAL &&
		     err != WSAENETUNREACH && err != WSAEHOSTUNREACH)) {
			return -1;
		}
		udp_pkt4 pi = {
			.ipi_addr = reply->ip.v4,
			.ipi_ifindex = reply->ifindex,
		};
		memcpy(UDP_DATA((udp_cmsg *)control.bytes), &pi, sizeof(pi));
		if (WSASendMsg(fd, &msg, 0, &n, NULL, NULL) == SOCKET_ERROR) {
			return -1;
		}
	}
	return n;
#else
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr msg = {
		.msg_name = (void *)peer, .msg_namelen = peer_len,
		.msg_iov = &iov, .msg_iovlen = 1,
		.msg_control = control.bytes, .msg_controllen = size,
	};
	return sendmsg(fd, &msg, 0);
#endif
}
