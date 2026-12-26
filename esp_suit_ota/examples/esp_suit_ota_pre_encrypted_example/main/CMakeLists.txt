idf_component_register(SRCS "pre_encrypted_example.c"
                       INCLUDE_DIRS "."
                       EMBED_FILES "keys/anchor_p256.bin"
                       EMBED_TXTFILES "keys/rsa_private.pem"
                       PRIV_REQUIRES nvs_flash app_update esp_netif esp_event esp_http_client mbedtls)

# Every build also writes <project>_pre_enc.bin, the same app encrypted with esp_encrypted_img.
# The release names that file, and the server stores it as it is.
create_esp_enc_img(${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.bin
                   ${CMAKE_CURRENT_LIST_DIR}/keys/rsa_private.pem
                   ${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}_pre_enc.bin app)
