#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <event2/buffer.h>
#include <sodium/core.h>
#include <sodium/crypto_auth_hmacsha256.h>
#include <sodium/randombytes.h>
#include <sodium/utils.h>

#include "secure_stream.h"

#define MAX_RECORD 16384
#define HELLO_SIZE (7 + 32)

_Static_assert(SECURE_KEY_BYTES == crypto_auth_hmacsha256_KEYBYTES &&
	SECURE_KEY_BYTES == crypto_auth_hmacsha256_BYTES, "invalid KDF key size");

struct direction {
	unsigned char key[SECURE_KEY_BYTES];
	uint64_t seq;
	bool finished;
};

struct secure_stream {
	const struct secure_config *config;
	unsigned char hello[HELLO_SIZE];
	struct direction tx, rx;
	struct evbuffer *plain;
};

int secure_parse(const char *value, struct secure_config *config)
{
	const char *colon = strchr(value, ':');
	if (config->cipher || !colon || !colon[1] ||
	    strlen(colon + 1) >= sizeof(config->key_path))
		return -EINVAL;

	config->cipher = secure_cipher_find(value, (size_t)(colon - value));
	if (!config->cipher)
		return -EINVAL;
	strcpy(config->key_path, colon + 1);
	return 0;
}

/* Called at startup, before worker threads or listeners are created. */
int secure_load_key(struct secure_config *config, char *detail, size_t size)
{
	if (size)
		detail[0] = '\0';
	if (!config->cipher)
		return 0;
	if (sodium_init() < 0) {
		snprintf(detail, size, "libsodium initialization failed");
		return -EIO;
	}

	FILE *fp = fopen(config->key_path, "rb");
	if (!fp)
		return -errno;

	/* Allow one CRLF and read one extra byte to detect oversized files. */
	const size_t digits = 2 * SECURE_KEY_BYTES;
	char hex[2 * SECURE_KEY_BYTES + 3];
	errno = 0;
	size_t n = fread(hex, 1, sizeof(hex), fp);
	int rc = ferror(fp) ? -(errno ? errno : EIO) : 0;
	fclose(fp);
	if (rc)
		goto out;
	if (n == sizeof(hex)) {
		snprintf(detail, size, "key file too long, expected exactly %zu ASCII hex digits "
			"with an optional newline", digits);
		rc = -EINVAL;
		goto out;
	}
	if (n && hex[n - 1] == '\n') {
		n--;
		if (n && hex[n - 1] == '\r')
			n--;
	}
	if (n != digits) {
		snprintf(detail, size, "expected %zu ASCII hex digits (%d-byte key), got %zu bytes. "
			"Generate with openssl rand -hex %d", digits, SECURE_KEY_BYTES, n, SECURE_KEY_BYTES);
		rc = -EINVAL;
	} else if (sodium_hex2bin(config->key, SECURE_KEY_BYTES, hex, n, NULL, NULL, NULL) != 0) {
		snprintf(detail, size, "invalid character in key file, expected %zu ASCII hex digits "
			"(0-9, a-f, A-F)", digits);
		rc = -EINVAL;
	}
out:
	sodium_memzero(hex, sizeof(hex));
	if (rc)
		secure_clear_key(config);
	return rc;
}

void secure_clear_key(struct secure_config *config)
{
	sodium_memzero(config->key, sizeof(config->key));
}

struct secure_stream *secure_start(const struct secure_config *config,
	bool server, bool proxy_v2, struct evbuffer *output)
{
	struct secure_stream *s = calloc(1, sizeof(*s));
	if (!s)
		return NULL;
	s->config = config;
	s->plain = evbuffer_new();
	memcpy(s->hello, "TPS\x01", 4);
	s->hello[4] = config->cipher->id;
	s->hello[5] = proxy_v2;
	s->hello[6] = server;
	randombytes_buf(s->hello + 7, 32);
	if (!s->plain || evbuffer_add(output, s->hello, HELLO_SIZE) < 0) {
		secure_free(s);
		return NULL;
	}
	return s;
}

void secure_free(struct secure_stream *s)
{
	if (!s)
		return;
	if (s->plain)
		evbuffer_free(s->plain);
	sodium_memzero(s, sizeof(*s));
	free(s);
}

bool secure_ready(const struct secure_stream *s)
{
	return s->rx.seq != 0;
}

bool secure_finished(const struct secure_stream *s)
{
	return s->rx.finished;
}

struct evbuffer *secure_plaintext(struct secure_stream *s)
{
	return s->plain;
}

/* seq=0 is the mandatory empty key confirmation. Later empty records
 * authenticate a half-close. No counter is ever transmitted or reset. */
static int seal_record(struct secure_stream *s, struct evbuffer *output,
	const unsigned char *data, size_t len)
{
	const struct secure_cipher *cipher = s->config->cipher;
	size_t total = 2 + len + cipher->tag_bytes;
	struct evbuffer_iovec v;
	if (s->tx.finished || s->tx.seq == UINT64_MAX || len > MAX_RECORD ||
	    evbuffer_reserve_space(output, total, &v, 1) != 1)
		return -1;
	unsigned char *p = v.iov_base;
	p[0] = (unsigned char)(len >> 8);
	p[1] = (unsigned char)len;
	if (cipher->seal(p + 2, data, len, p, s->tx.seq, s->tx.key) != 0)
		return -1;
	v.iov_len = total;
	if (evbuffer_commit_space(output, &v, 1) != 0)
		return -1;
	s->tx.seq++;
	return 0;
}

static int receive_hello(struct secure_stream *s, struct evbuffer *input,
	struct evbuffer *output)
{
	unsigned char peer[HELLO_SIZE];
	if (evbuffer_remove(input, peer, sizeof(peer)) != HELLO_SIZE ||
	    memcmp(peer, s->hello, 6) || peer[6] != (s->hello[6] ^ 1))
		return -1;

	/* Fixed-length transcript: both nonces, suite, version, roles, PROXY mode.
	 * The last byte names the sender of records protected by this key. */
	unsigned char transcript[2 * HELLO_SIZE + 1];
	bool server = s->hello[6];
	memcpy(transcript, server ? peer : s->hello, HELLO_SIZE);
	memcpy(transcript + HELLO_SIZE, server ? s->hello : peer, HELLO_SIZE);
	transcript[2 * HELLO_SIZE] = server;
	if (crypto_auth_hmacsha256(s->tx.key, transcript, sizeof(transcript), s->config->key))
		return -1;
	transcript[2 * HELLO_SIZE] = !server;
	if (crypto_auth_hmacsha256(s->rx.key, transcript, sizeof(transcript), s->config->key))
		return -1;
	return seal_record(s, output, NULL, 0);
}

int secure_receive(struct secure_stream *s, struct evbuffer *input,
	struct evbuffer *output)
{
	if (!s->tx.seq) {
		if (evbuffer_get_length(input) < HELLO_SIZE)
			return 0;
		if (receive_hello(s, input, output) != 0)
			return -1;
	}

	const struct secure_cipher *cipher = s->config->cipher;
	while (evbuffer_get_length(input)) {
		if (s->rx.finished || s->rx.seq == UINT64_MAX)
			return -1;
		if (evbuffer_get_length(input) < 2)
			break;
		const unsigned char *p = evbuffer_pullup(input, 2);
		if (!p)
			return -1;
		size_t len = (size_t)p[0] << 8 | p[1];
		if (len > MAX_RECORD || (s->rx.seq == 0 && len))
			return -1;
		size_t total = 2 + len + cipher->tag_bytes;
		if (evbuffer_get_length(input) < total)
			break;
		p = evbuffer_pullup(input, total);
		if (!p)
			return -1;

		/* Publish bytes only after authentication. Empty records verify
		 * with a NULL destination and never contribute plaintext. */
		struct evbuffer_iovec v = {0};
		if (len && evbuffer_reserve_space(s->plain, len, &v, 1) != 1)
			return -1;
		if (cipher->open(v.iov_base, p + 2, total - 2, p, s->rx.seq, s->rx.key))
			return -1;
		if (len) {
			v.iov_len = len;
			if (evbuffer_commit_space(s->plain, &v, 1) != 0)
				return -1;
		} else if (s->rx.seq) {
			s->rx.finished = true;
		}
		s->rx.seq++;
		evbuffer_drain(input, total);
	}
	return 0;
}

int secure_write(struct secure_stream *s, struct evbuffer *output,
	const unsigned char *data, size_t len)
{
	if (!s)
		return evbuffer_add(output, data, len);
	if (!secure_ready(s))
		return -1;
	while (len) {
		size_t n = len > MAX_RECORD ? MAX_RECORD : len;
		if (seal_record(s, output, data, n) != 0)
			return -1;
		data += n;
		len -= n;
	}
	return 0;
}

int secure_transfer(struct secure_stream *s, struct evbuffer *output,
	struct evbuffer *input)
{
	if (!s)
		return evbuffer_add_buffer(output, input);
	while (evbuffer_get_length(input)) {
		size_t n = evbuffer_get_length(input);
		if (n > MAX_RECORD)
			n = MAX_RECORD;
		const unsigned char *p = evbuffer_pullup(input, n);
		if (!p || secure_write(s, output, p, n) != 0)
			return -1;
		evbuffer_drain(input, n);
	}
	return 0;
}

int secure_finish(struct secure_stream *s, struct evbuffer *output)
{
	if (!s)
		return 0;
	if (!secure_ready(s) || seal_record(s, output, NULL, 0) != 0)
		return -1;
	s->tx.finished = true;
	return 0;
}
