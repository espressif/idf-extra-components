idf_component_register(
    SRCS
        "ecat_coe_example_main.c"
        "ecat_coe_example_app.c"

    PRIV_REQUIRES
        console
        esp_eth
        esp_event
        esp_timer

    INCLUDE_DIRS
    "."
)
