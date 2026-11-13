idf_component_register(
    SRCS "main.c" "app_config.c" "pump.c" "scheduler.c" "wifi.c" "web_server.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES nvs_flash esp_wifi esp_netif esp_event esp_http_server esp_timer
                  esp_driver_gpio esp_driver_ledc esp_driver_pcnt
    EMBED_TXTFILES "index.html")
