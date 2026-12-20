idf_component_register(SRCS "main.c" "power.c" "settings.c" "receiver.c" "network.c" "pages.c" "screen.c" "astro.c" "display.c" "stream.c" "radio.c"
    PRIV_REQUIRES esp_adc esp_pm json esp_driver_spi esp_driver_i2c timing esp_driver_uart esp_driver_gpio esp_driver_mcpwm esp_timer
                  esp_wifi esp_event esp_netif nvs_flash esp_psram esp_http_server lwip)
