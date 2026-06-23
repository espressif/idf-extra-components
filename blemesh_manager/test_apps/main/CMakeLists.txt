idf_component_register(SRCS "blemesh_manager_test.c" "test_cfg_stubs.c" "test_cfg_watchdog.c" "test_deadline.c" "test_tx.c" "test_heartbeat.c" "test_node_reset.c" "test_unprov.c"
                    INCLUDE_DIRS "."
                    PRIV_INCLUDE_DIRS "../../src"
                    REQUIRES blemesh_manager bt
                    PRIV_REQUIRES unity nvs_flash
                    WHOLE_ARCHIVE)

target_link_libraries(${COMPONENT_LIB} INTERFACE
                      "-Wl,--wrap=esp_ble_mesh_config_client_get_state"
                      "-Wl,--wrap=esp_ble_mesh_config_client_set_state"
                      "-Wl,--wrap=esp_ble_mesh_provisioner_delete_node_with_addr"
                      "-Wl,--wrap=esp_ble_mesh_provisioner_get_node_with_addr"
                      "-Wl,--wrap=esp_ble_mesh_provisioner_get_node_table_entry"
                      "-Wl,--wrap=esp_ble_mesh_provisioner_store_node_comp_data"
                      "-Wl,--wrap=esp_ble_mesh_generic_client_get_state"
                      "-Wl,--wrap=esp_ble_mesh_generic_client_set_state"
                      "-Wl,--wrap=esp_ble_mesh_light_client_get_state")
