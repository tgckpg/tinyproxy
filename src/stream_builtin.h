#ifndef STREAM_BUILTIN_H
#define STREAM_BUILTIN_H

#include "route_runtime.h"

int stream_builtin_response(const struct route *route, const struct sockaddr_storage *peer,
	struct x_builtin_response *res);
int start_stream_builtin(conn_t *conn);

#endif
