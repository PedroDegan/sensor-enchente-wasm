idf_component_register(
    SRCS "main.c"
    INCLUDE_DIRS "."
    REQUIRES
        mqtt
        esp_wifi
        nvs_flash
        esp_driver_gpio
        esp_adc
        esp_event
        mdns
        json
)
