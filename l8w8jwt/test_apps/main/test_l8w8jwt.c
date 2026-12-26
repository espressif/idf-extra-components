/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "unity.h"
#include "l8w8jwt/encode.h"
#include "l8w8jwt/decode.h"
#include "l8w8jwt/keygen.h"
#include "l8w8jwt/util.h"

int example_jwt_decode(char *jwt, const unsigned char *pubkey, enum l8w8jwt_validation_result *validation_result)
{
    struct l8w8jwt_decoding_params params;
    l8w8jwt_decoding_params_init(&params);

    params.alg = L8W8JWT_ALG_ES256;

    params.jwt = jwt;
    params.jwt_length = strlen(jwt);

    params.verification_key = (unsigned char *)pubkey;
    params.verification_key_length = strlen((const char *)pubkey);

    params.validate_iss = "Black Mesa";
    params.validate_iss_length = strlen(params.validate_iss);

    params.validate_sub = "Gordon Freeman";
    params.validate_sub_length = strlen(params.validate_sub);

    params.validate_exp = 1;
    params.exp_tolerance_seconds = 60;

    params.validate_iat = 1;
    params.iat_tolerance_seconds = 0;

    int ret = l8w8jwt_decode(&params, validation_result, NULL, NULL);
    printf("%d\n", *validation_result);
    return ret;
}

int example_jwt_encode(const unsigned char *pvtkey, char **jwt)
{
    size_t jwt_length;

    struct l8w8jwt_claim payload_claims[] = {
        {
            .key = "ctx",
            .key_length = 3,
            .value = "Unforeseen Consequences",
            .value_length = strlen("Unforeseen Consequences"),
            .type = L8W8JWT_CLAIM_TYPE_STRING
        },
    };

    struct l8w8jwt_encoding_params params;
    l8w8jwt_encoding_params_init(&params);

    params.alg = L8W8JWT_ALG_ES256;

    params.sub = "Gordon Freeman";
    params.sub_length = strlen("Gordon Freeman");

    params.iss = "Black Mesa";
    params.iss_length = strlen("Black Mesa");

    params.aud = "Administrator";
    params.aud_length = strlen("Administrator");

    params.iat = time(NULL);
    params.exp = time(NULL) + 600; // Set to expire after 10 minutes (600 seconds).

    params.additional_payload_claims = payload_claims;
    params.additional_payload_claims_count = sizeof(payload_claims) / sizeof(struct l8w8jwt_claim);

    params.secret_key = (unsigned char *)pvtkey;
    params.secret_key_length = strlen((const char *)pvtkey);

    params.out = jwt;
    params.out_length = &jwt_length;

    return l8w8jwt_encode(&params);
}

TEST_CASE("Verify encoded and signed JWT", "[l8w8jwt]")
{
    static unsigned char pvtkey[L8W8JWT_ECDSA_KEYGEN_PRIVATE_PEM_SIZE], pubkey[L8W8JWT_ECDSA_KEYGEN_PUBLIC_PEM_SIZE];
    TEST_ASSERT_EQUAL_HEX32(L8W8JWT_SUCCESS, l8w8jwt_generate_ecdsa_keypair(L8W8JWT_ALG_ES256, pubkey, sizeof(pubkey), NULL, pvtkey, sizeof(pvtkey), NULL, NULL, 0));

    char *jwt = NULL;
    TEST_ASSERT_EQUAL_HEX32(L8W8JWT_SUCCESS, example_jwt_encode(pvtkey, &jwt));
    TEST_ASSERT_NOT_NULL(jwt);

    enum l8w8jwt_validation_result validation_result = L8W8JWT_NBF_FAILURE;
    TEST_ASSERT_EQUAL_HEX32(L8W8JWT_SUCCESS, example_jwt_decode(jwt, pubkey, &validation_result));
    TEST_ASSERT_EQUAL_HEX32(L8W8JWT_VALID, validation_result);

    /* Never forget to free the jwt string! */
    l8w8jwt_free(jwt);
}

void app_main(void)
{
    unity_run_menu();
}
