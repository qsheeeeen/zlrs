/* SPDX-License-Identifier: Apache-2.0 */

/* Native simulation replaces only the hardware hash operation. */
#include "platform/sha256.h"
#include <psa/crypto.h>
#include <zephyr/kernel.h>

void zlrs_sha256(const uint8_t *first, size_t first_len, const uint8_t *second, size_t second_len,
		 uint8_t out[ZLRS_SHA256_LEN])
{
	psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
	size_t len;

	if (psa_hash_setup(&hash, PSA_ALG_SHA_256) != PSA_SUCCESS ||
	    (first_len && psa_hash_update(&hash, first, first_len) != PSA_SUCCESS) ||
	    (second_len && psa_hash_update(&hash, second, second_len) != PSA_SUCCESS) ||
	    psa_hash_finish(&hash, out, ZLRS_SHA256_LEN, &len) != PSA_SUCCESS ||
	    len != ZLRS_SHA256_LEN) {
		k_panic();
	}
}
