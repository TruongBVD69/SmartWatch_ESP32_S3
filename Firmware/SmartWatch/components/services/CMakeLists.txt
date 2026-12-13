idf_component_register(
    SRCS
        "services.c"
        "battery_service.c"
        "time_service.c"
        "sensor_service.c"
        "audio_service.c"
        "storage_service.c"
        "ui_sound.c"
        "ble_service.c"
        "wifi_service.c"
        "weather_service.c"
        "media_sync_service.c"
        "youtube_service.c"
    INCLUDE_DIRS "include"
    REQUIRES platform kernel esp_system bt
    PRIV_REQUIRES esp_http_client esp_netif mbedtls
    EMBED_TXTFILES
        "certs/media_ca_bundle.pem"
        "certs/media_server_leaf.test.pem"
)
