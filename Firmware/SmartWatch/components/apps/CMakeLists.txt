idf_component_register(
    SRCS
        "apps.c"
        "watchface_app.c"
        "launcher_app.c"
        "settings_app.c"
        "diagnostics_app.c"
        "videoplayer_app.c"
    INCLUDE_DIRS "include"
    REQUIRES kernel services ui
    PRIV_REQUIRES esp_app_format esp_hw_support esp_new_jpeg avi_player
)
