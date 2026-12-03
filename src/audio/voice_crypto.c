/* SPDX-License-Identifier: Apache-2.0
 *
 * The nRF52840 cannot use link encryption on a CIS, so each LC3 frame is encrypted
 * here with AES-128-CCM. A lost packet must not affect the next one, so every frame
 * carries what the receiver needs to build its nonce:
 *
 *   nonce = sender role (1) | session (4) | counter (2) | zero padding (6)
 *
 * A nonce must never repeat under one key. Each call starts a new random session,
 * and a counter wrap (about every 11 minutes at 100 frames/s) starts another.
 *
 * Copied from LE_Audio's cis_duplex. Session 0 is reserved for SafeNet probes.
 *
 * Limitation: with a fixed shared key, frames recorded from an earlier session can
 * be replayed at the start of a call. Stopping that needs a fresh value exchanged
 * at call setup, which belongs with real key provisioning.
 */
#include <errno.h>
#include <string.h>
#include <psa/crypto.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/printk.h>
#include "voice_crypto.h"
#if defined(CONFIG_SN_WEARABLE_VOICE)
#include "sn_prov.h"
#endif

#define NONCE_LEN 13U
#define ALG       PSA_ALG_AEAD_WITH_SHORTENED_TAG(PSA_ALG_CCM, VOICE_CRYPTO_TAG_LEN)

#define ROLE_CENTRAL    0x01U
#define ROLE_PERIPHERAL 0x02U
#define TX_ROLE (IS_ENABLED(CONFIG_CIS_CENTRAL) ? ROLE_CENTRAL : ROLE_PERIPHERAL)
#define RX_ROLE (IS_ENABLED(CONFIG_CIS_CENTRAL) ? ROLE_PERIPHERAL : ROLE_CENTRAL)

static psa_key_id_t key_id;
static uint32_t tx_session;
static uint16_t tx_counter;
static uint32_t rx_session;
static uint16_t rx_counter;
static bool rx_valid;

static void make_nonce(uint8_t nonce[NONCE_LEN], uint8_t role, const uint8_t *header)
{
	memset(nonce, 0, NONCE_LEN);
	nonce[0] = role;
	memcpy(&nonce[1], header, VOICE_CRYPTO_HEADER_LEN);
}

static int hex_to_key(const char *hex, uint8_t key[16])
{
	if (hex2bin(hex, strlen(hex), key, 16) != 16) {
		return -EINVAL;
	}
	return 0;
}

static int new_tx_session(void)
{
	/* Session 0 marks a probe frame (safenet_proto.h): never use it. */
	do {
		if (psa_generate_random((uint8_t *)&tx_session, sizeof(tx_session)) !=
		    PSA_SUCCESS) {
			return -EIO;
		}
	} while (tx_session == 0U);
	tx_counter = 0U;
	return 0;
}

int voice_crypto_new_call(void)
{
	rx_valid = false;
	return new_tx_session();
}

int voice_crypto_seal(const uint8_t *frame, size_t len, uint8_t *out)
{
	uint8_t nonce[NONCE_LEN];
	size_t written;

	if (tx_counter == UINT16_MAX) {
		int err = new_tx_session();

		if (err != 0) {
			return err;
		}
	}
	sys_put_le32(tx_session, out);
	sys_put_le16(tx_counter++, &out[4]);
	make_nonce(nonce, TX_ROLE, out);
	psa_status_t status = psa_aead_encrypt(key_id, ALG, nonce, sizeof(nonce), out,
					       VOICE_CRYPTO_HEADER_LEN, frame, len,
					       &out[VOICE_CRYPTO_HEADER_LEN],
					       len + VOICE_CRYPTO_TAG_LEN, &written);

	if (status != PSA_SUCCESS) {
		printk("psa_aead_encrypt: %d\n", (int)status);
		return -EIO;
	}
	return 0;
}

static int open_as(uint8_t role, const uint8_t *in, size_t len, uint8_t *out)
{
	uint8_t nonce[NONCE_LEN];
	size_t written;

	make_nonce(nonce, role, in);
	psa_status_t status = psa_aead_decrypt(key_id, ALG, nonce, sizeof(nonce), in,
					       VOICE_CRYPTO_HEADER_LEN,
					       &in[VOICE_CRYPTO_HEADER_LEN],
					       len - VOICE_CRYPTO_HEADER_LEN, out,
					       len - VOICE_CRYPTO_OVERHEAD, &written);

	if (status != PSA_SUCCESS) {
		if (status != PSA_ERROR_INVALID_SIGNATURE) {
			printk("psa_aead_decrypt: %d\n", (int)status);
		}
		return -EBADMSG;
	}
	return 0;
}

int voice_crypto_open(const uint8_t *in, size_t len, uint8_t *out)
{
	uint32_t session;
	uint16_t counter;
	int err;

	if (len <= VOICE_CRYPTO_OVERHEAD) {
		return -EMSGSIZE;
	}
	session = sys_get_le32(in);
	counter = sys_get_le16(&in[4]);
	/* Within a session the counter only moves forward. */
	if (rx_valid && session == rx_session && counter <= rx_counter) {
		return -EALREADY;
	}
	err = open_as(RX_ROLE, in, len, out);
	if (err != 0) {
		return err;
	}
	rx_session = session;
	rx_counter = counter;
	rx_valid = true;
	return 0;
}

static int self_test(void)
{
	/* In RAM: the crypto hardware uses DMA, which cannot read flash. */
	uint8_t frame[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	uint8_t sealed[sizeof(frame) + VOICE_CRYPTO_OVERHEAD];
	uint8_t opened[sizeof(frame)];
	uint32_t before;
	int err;

	/* Round trip, as the peer role would see it. */
	err = voice_crypto_seal(frame, sizeof(frame), sealed);
	if (err != 0) {
		return err;
	}
	if (memcmp(&sealed[VOICE_CRYPTO_HEADER_LEN], frame, sizeof(frame)) == 0) {
		return -EFAULT; /* Not encrypted */
	}
	err = open_as(TX_ROLE, sealed, sizeof(sealed), opened);
	if (err != 0 || memcmp(opened, frame, sizeof(frame)) != 0) {
		return -EFAULT;
	}
	/* A damaged frame must be rejected, and so must one from the wrong direction. */
	sealed[VOICE_CRYPTO_HEADER_LEN] ^= 0x01U;
	if (open_as(TX_ROLE, sealed, sizeof(sealed), opened) == 0) {
		return -EFAULT;
	}
	sealed[VOICE_CRYPTO_HEADER_LEN] ^= 0x01U;
	if (open_as(RX_ROLE, sealed, sizeof(sealed), opened) == 0) {
		return -EFAULT;
	}
	/* Time one encrypt of an audio-sized frame. */
	{
		uint8_t audio[CONFIG_CIS_OCTETS] = {0};
		uint8_t out[CONFIG_CIS_OCTETS + VOICE_CRYPTO_OVERHEAD];

		before = k_cycle_get_32();
		err = voice_crypto_seal(audio, sizeof(audio), out);
		printk("Voice encryption ready: %u us per frame, +%u bytes\n",
		       k_cyc_to_us_floor32(k_cycle_get_32() - before), VOICE_CRYPTO_OVERHEAD);
	}
	return err;
}

int voice_crypto_init(void)
{
	psa_key_attributes_t attrs = PSA_KEY_ATTRIBUTES_INIT;
	uint8_t key[16];
	int err = 0;

#if defined(CONFIG_SN_WEARABLE_VOICE)
	/* The key the totem provisioned for this wearable (sn_prov), if any. */
	if (sn_prov_voice_key(key)) {
		printk("Voice key: provisioned\n");
	} else
#endif
	{
		printk("Voice key: CONFIG_CIS_DEV_KEY (development placeholder)\n");
		err = hex_to_key(CONFIG_CIS_DEV_KEY, key);
	}
	if (err != 0) {
		return err;
	}
	psa_status_t status = psa_crypto_init();

	if (status != PSA_SUCCESS) {
		printk("psa_crypto_init: %d\n", (int)status);
		return -EIO;
	}
	psa_set_key_usage_flags(&attrs, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
	psa_set_key_algorithm(&attrs, ALG);
	psa_set_key_type(&attrs, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&attrs, 128);
	psa_set_key_lifetime(&attrs, PSA_KEY_LIFETIME_VOLATILE);
	status = psa_import_key(&attrs, key, sizeof(key), &key_id);
	if (status != PSA_SUCCESS) {
		printk("psa_import_key: %d\n", (int)status);
		return -EIO;
	}
	memset(key, 0, sizeof(key));
	err = voice_crypto_new_call();
	if (err != 0) {
		return err;
	}
	return self_test();
}
