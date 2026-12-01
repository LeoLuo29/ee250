idf_component_register(SRCS "station_main.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES esp_wifi esp_netif esp_event nvs_flash
                                     esp_timer esp_driver_gpio)
