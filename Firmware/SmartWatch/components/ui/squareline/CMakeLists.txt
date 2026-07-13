SET(SOURCES components/ui_comp_stepgroup.c
    components/ui_comp.c
    screens/ui_WatchFace.c
    screens/ui_Launcher.c
    screens/ui_Notification.c
    screens/ui_Settings.c
    screens/ui_XiaoZhi.c
    screens/ui_Music.c
    screens/ui_Recorder.c
    screens/ui_Boot.c
    ui.c
    components/ui_comp_hook.c
    ui_helpers.c
    images/ui_img_flash_png.c
    images/ui_img_step_png.c
    images/ui_img_weather_sun_cloud_png.c
    fonts/ui_font_H1.c
    fonts/ui_font_Number_big.c
    fonts/ui_font_Number_extra.c
    fonts/ui_font_Subtitle.c
    fonts/ui_font_Title.c)

add_library(ui ${SOURCES})
