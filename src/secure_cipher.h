#ifndef SECURE_CIPHER_H
#define SECURE_CIPHER_H

#include <stddef.h>
#include <stdint.h>

#define SECURE_KEY_BYTES 32

/* A v1 suite takes a 256-bit directional key and a unique record number.
 * seal appends tag_bytes. open returns zero only after authentication.
 * Both authenticate the two-byte length header as associated data. */
struct secure_cipher {
	const char *name;
	uint8_t id;
	size_t tag_bytes;
	int (*seal)(unsigned char *out, const unsigned char *in, size_t len,
		const unsigned char header[2], uint64_t seq, const unsigned char *key);
	int (*open)(unsigned char *out, const unsigned char *in, size_t len,
		const unsigned char header[2], uint64_t seq, const unsigned char *key);
};

const struct secure_cipher *secure_cipher_find(const char *name, size_t len);

#endif
