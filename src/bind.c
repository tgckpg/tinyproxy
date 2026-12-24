#include "klog.h"
#include "compat_cpu.h"

#include "bind.h"

#define BIND_WAIT_INTERVAL_MS 100

int bind_with_wait(
	evutil_socket_t fd,
	const struct sockaddr *addr,
	socklen_t addr_len,
	const struct endpoint *listen_ep, int wait_sec)
{
	int64_t waited_ms = 0;
	int64_t wait_ms = (int64_t)wait_sec * 1000;

	for (;;) {
		if (bind(fd, addr, addr_len) == 0) {
			if(0 < waited_ms) {
				LOG_INFO("listener bound after wait",
					"listen", _LOGV_ENDPOINT(listen_ep));
			}
			return 0;
		}

		int err = EVUTIL_SOCKET_ERROR();

#ifdef _WIN32
		bool in_use = err == WSAEADDRINUSE;
#else
		bool in_use = err == EADDRINUSE;
#endif
		if (!in_use || waited_ms >= wait_ms) {
			return err ? -err : -EIO;
		}

		if (waited_ms == 0) {
			LOG_WARN("listener address in use, waiting to bind",
				"listen", _LOGV_ENDPOINT(listen_ep),
				"timeout", _LOGV(wait_sec));
		}

		sleep_ms(BIND_WAIT_INTERVAL_MS);
		waited_ms += BIND_WAIT_INTERVAL_MS;
	}
}

