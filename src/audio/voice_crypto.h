/* SPDX-License-Identifier: Apache-2.0 */
#ifndef VOICE_CRYPTO_H_
#define VOICE_CRYPTO_H_
#include <stddef.h>
#include <stdint.h>

/* Encrypted frame: session (4) | counter (2) | AES-128-CCM ciphertext | tag (4). */
#define VOICE_CRYPTO_HEADER_LEN   6U
#define VOICE_CRYPTO_TAG_LEN      4U
#define VOICE_CRYPTO_OVERHEAD     (VOICE_CRYPTO_HEADER_LEN + VOICE_CRYPTO_TAG_LEN)

/* Imports the key and runs a self-test. Returns 0 or a negative errno. */
int voice_crypto_init(void);

/* Call at the start of each call: new random session for what we send, and
 * forget the peer's previous session.
 */
int voice_crypto_new_call(void);

/* out must hold len + VOICE_CRYPTO_OVERHEAD bytes. Returns 0 or a negative errno. */
int voice_crypto_seal(const uint8_t *frame, size_t len, uint8_t *out);

/* len is the encrypted frame's length; out holds len - VOICE_CRYPTO_OVERHEAD bytes.
 * Returns 0, or a negative errno for a frame that is forged, damaged or replayed.
 */
int voice_crypto_open(const uint8_t *in, size_t len, uint8_t *out);
#endif /* VOICE_CRYPTO_H_ */
