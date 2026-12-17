#ifndef TINYPROXY_RUDP_H
#define TINYPROXY_RUDP_H

#include "stream_route.h"

int rudp_start(struct stream_route_ctx *ctx);
void rudp_stop(struct stream_route_ctx *ctx);
void rudp_accept_tcp(struct rudp_route *route, evutil_socket_t fd);
#endif
