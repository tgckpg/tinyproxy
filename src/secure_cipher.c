#include <string.h>
#include <sodium/crypto_aead_chacha20poly1305.h>

#include "secure_cipher.h"

_Static_assert(SECURE_KEY_BYTES == crypto_aead_chacha20poly1305_ietf_KEYBYTES,
	"invalid ChaCha20 key size");

static void chacha_nonce(unsigned char nonce[12], uint64_t seq)
{
	memset(nonce, 0, 4);
	for (int i = 0; i < 8; ++i)
		nonce[11 - i] = (unsigned char)(seq >> (8 * i));
}

static int chacha_seal(unsigned char *out, const unsigned char *in, size_t len,
	const unsigned char header[2], uint64_t seq, const unsigned char *key)
{
	unsigned char nonce[12];
	chacha_nonce(nonce, seq);
	return crypto_aead_chacha20poly1305_ietf_encrypt(out, NULL, in, len,
		header, 2, NULL, nonce, key);
}

static int chacha_open(unsigned char *out, const unsigned char *in, size_t len,
	const unsigned char header[2], uint64_t seq, const unsigned char *key)
{
	unsigned char nonce[12];
	chacha_nonce(nonce, seq);
	return crypto_aead_chacha20poly1305_ietf_decrypt(out, NULL, NULL, in, len,
		header, 2, nonce, key);
}

/* IDs are part of the wire format. Never reuse them or try a fallback. */
static const struct secure_cipher ciphers[] = {
	{ "chacha20-poly1305", 1, crypto_aead_chacha20poly1305_ietf_ABYTES,
	  chacha_seal, chacha_open },
};

const struct secure_cipher *secure_cipher_find(const char *name, size_t len)
{
	for (size_t i = 0; i < sizeof(ciphers) / sizeof(ciphers[0]); ++i) {
		if (strlen(ciphers[i].name) == len && !memcmp(name, ciphers[i].name, len))
			return &ciphers[i];
	}
	return NULL;
}
