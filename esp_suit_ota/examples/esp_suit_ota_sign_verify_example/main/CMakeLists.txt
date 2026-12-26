idf_component_register(SRCS "sign_verify_example.c"
                       INCLUDE_DIRS "."
                       EMBED_FILES "keys/anchor_p256.bin" "keys/anchor_p256_next.bin"
                       PRIV_REQUIRES nvs_flash app_update bootloader_support esp_netif esp_event
                                     esp_http_client mbedtls)
