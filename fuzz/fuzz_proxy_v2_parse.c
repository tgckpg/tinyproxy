#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "proxy_proto_v2.h"

static void check_parse(const uint8_t *data, size_t size)
{
	struct sockaddr_storage src = {0}, dst = {0};
	socklen_t src_len = 0, dst_len = 0;
	size_t header_len = 0;
	bool has_addresses = false;
	int rc = proxy_v2_parse_tcp(data, size, &src, &src_len,
		&dst, &dst_len, &header_len, &has_addresses);

	if (rc == -EINVAL || rc == -EAGAIN)
		return;
	if (rc != 0 || size < 16 || header_len > size ||
	    header_len != 16 + (((size_t)data[14] << 8) | data[15]) ||
	    memcmp(data, PROXY_V2_SIG, 12) != 0)
		abort();

	if (!has_addresses)
		return;
	if (data[12] != PP2_VERSION_CMD_PROXY)
		abort();
	if (data[13] == (PP2_FAM_INET | PP2_TRANS_STREAM)) {
		const struct sockaddr_in *s = (const struct sockaddr_in *)&src;
		const struct sockaddr_in *d = (const struct sockaddr_in *)&dst;
		if (header_len < 28 || src_len != sizeof(*s) || dst_len != sizeof(*d) ||
		    s->sin_family != AF_INET || d->sin_family != AF_INET ||
		    memcmp(&s->sin_addr, data + 16, 4) != 0 ||
		    memcmp(&d->sin_addr, data + 20, 4) != 0 ||
		    memcmp(&s->sin_port, data + 24, 2) != 0 ||
		    memcmp(&d->sin_port, data + 26, 2) != 0)
			abort();
	} else if (data[13] == (PP2_FAM_INET6 | PP2_TRANS_STREAM)) {
		const struct sockaddr_in6 *s = (const struct sockaddr_in6 *)&src;
		const struct sockaddr_in6 *d = (const struct sockaddr_in6 *)&dst;
		if (header_len < 52 || src_len != sizeof(*s) || dst_len != sizeof(*d) ||
		    s->sin6_family != AF_INET6 || d->sin6_family != AF_INET6 ||
		    memcmp(&s->sin6_addr, data + 16, 16) != 0 ||
		    memcmp(&d->sin6_addr, data + 32, 16) != 0 ||
		    memcmp(&s->sin6_port, data + 48, 2) != 0 ||
		    memcmp(&d->sin6_port, data + 50, 2) != 0)
			abort();
	} else {
		abort();
	}
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
	/* Raw bytes exercise bad signatures, commands, families and lengths. */
	check_parse(data, size);

	/* Force the signature while leaving the rest of the header unconstrained. */
	uint8_t frame[PROXY_V2_MAX_HEADER + 1] = {0};
	memcpy(frame, PROXY_V2_SIG, 12);
	size_t copied = size < 65535 ? size : 65535;
	if (copied)
		memcpy(frame + 12, data, copied);
	check_parse(frame, 12 + copied);

	/* Build valid frames so mutations reach the IPv4/IPv6 and TLV paths. */
	unsigned selector = size ? data[0] : 0;
	uint8_t command = (selector & 1) ? 0x20 : 0x21;
	uint8_t family = (selector & 2) ? 0x21 : ((selector & 4) ? 0x00 : 0x11);
	size_t addr_len = command == 0x21 && family == 0x11 ? 12 :
		command == 0x21 && family == 0x21 ? 36 : 0;
	size_t extra_len = size > 1 ? size - 1 : 0;
	if (extra_len > 65535 - addr_len)
		extra_len = 65535 - addr_len;
	size_t payload_len = addr_len + extra_len;

	memset(frame + 12, 0, 4 + payload_len + 1);
	frame[12] = command;
	frame[13] = family;
	frame[14] = (uint8_t)(payload_len >> 8);
	frame[15] = (uint8_t)payload_len;
	if (extra_len)
		memcpy(frame + 16 + addr_len, data + 1, extra_len);
	frame[16 + payload_len] = 0x42; /* Application data is not part of the header. */

	check_parse(frame, 16 + payload_len + 1);
	check_parse(frame, 16 + payload_len - 1);
	check_parse(frame, 15);
	return 0;
}
