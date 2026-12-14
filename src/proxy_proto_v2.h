#ifndef PROXY_PROTO_V2_H
#define PROXY_PROTO_V2_H

#include <stdbool.h>
#include <stddef.h>
#include "compat.h"

#define PROXY_V2_SIG "\r\n\r\n\0\r\nQUIT\n"
#define PROXY_V2_MAX_HEADER 65551

#define PP2_VERSION_CMD_PROXY 0x21

#define PP2_FAM_INET     0x10
#define PP2_FAM_INET6    0x20
#define PP2_FAM_UNIX     0x30

#define PP2_TRANS_STREAM 0x01
#define PP2_TRANS_DGRAM  0x02

/* Returns 0 for a complete header, -EAGAIN for an incomplete one, or -EINVAL. */
int proxy_v2_parse_tcp(const unsigned char *buf, size_t len,
	struct sockaddr_storage *src, socklen_t *src_len,
	struct sockaddr_storage *dst, socklen_t *dst_len,
	size_t *header_len, bool *has_addresses);

int proxy_v2_build(
	unsigned char *buf,
	size_t buf_len,
	const struct sockaddr *src,
	socklen_t src_len,
	const struct sockaddr *dst,
	socklen_t dst_len,
	int sock_type,
	size_t *out_len
);

#endif
