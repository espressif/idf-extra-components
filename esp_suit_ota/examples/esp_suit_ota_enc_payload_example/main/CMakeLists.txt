idf_component_register(SRCS "enc_payload_example.c"
                       INCLUDE_DIRS "."
                       EMBED_FILES "keys/anchor_p256.bin" "keys/device_key.bin"
                       PRIV_REQUIRES nvs_flash app_update esp_netif esp_event esp_http_client mbedtls)
