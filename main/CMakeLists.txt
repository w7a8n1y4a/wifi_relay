idf_component_register(
    SRCS "app_main.c" "provision.c" "../common/relay_command.c"
    INCLUDE_DIRS "." "../common"
    REQUIRES pepeunit_esp_idf_client esp_driver_gpio esp_driver_ledc esp_timer
             app_update esp_partition nvs_flash
)
