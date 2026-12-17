#ifndef SECURE_STREAM_H
#define SECURE_STREAM_H

#include <stdbool.h>
#include "secure_cipher.h"

struct evbuffer;
struct secure_stream;

struct secure_config {
	const struct secure_cipher *cipher;
	char key_path[512];
	unsigned char key[SECURE_KEY_BYTES];
};

int secure_parse(const char *value, struct secure_config *config);
/* On failure, detail contains a format diagnostic or is empty for -errno. */
int secure_load_key(struct secure_config *config, char *detail, size_t size);
void secure_clear_key(struct secure_config *config);

struct secure_stream *secure_start(const struct secure_config *config,
	bool server, bool proxy_v2, struct evbuffer *output);
void secure_free(struct secure_stream *stream);
bool secure_ready(const struct secure_stream *stream);
bool secure_finished(const struct secure_stream *stream);
struct evbuffer *secure_plaintext(struct secure_stream *stream);

/* Incrementally process handshake and complete records. Partial input stays
 * in the socket buffer. Any error is fatal to the entire connection. */
int secure_receive(struct secure_stream *stream, struct evbuffer *input,
	struct evbuffer *output);
int secure_write(struct secure_stream *stream, struct evbuffer *output,
	const unsigned char *data, size_t len);
int secure_transfer(struct secure_stream *stream, struct evbuffer *output,
	struct evbuffer *input);
int secure_finish(struct secure_stream *stream, struct evbuffer *output);

#endif
