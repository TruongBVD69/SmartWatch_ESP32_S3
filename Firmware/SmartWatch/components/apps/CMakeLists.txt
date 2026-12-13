idf_component_register(
    SRCS
        "apps.c"
        "watchface_app.c"
        "launcher_app.c"
        "settings_app.c"
        "diagnostics_app.c"
        "videoplayer_app.c"
        "music_app.c"
        "recorder_app.c"
        "ota_app.c"
        "camera_app.c"
        "steps_app.c"
    INCLUDE_DIRS "include"
    REQUIRES kernel services ui
    PRIV_REQUIRES esp_app_format esp_hw_support esp_new_jpeg avi_player esp_http_client app_update esp_partition spi_flash spiffs heap esp_timer
)
