#include "ui_squareline_theme.h"

#include "ui.h"

void ui_squareline_theme_apply_screen(lv_obj_t *screen)
{
    if (screen == NULL) {
        return;
    }

    lv_obj_set_style_bg_color(screen, lv_color_hex(0x000000), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(screen, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
}

void ui_squareline_theme_apply_launcher_button(lv_obj_t *button)
{
    if (button == NULL) {
        return;
    }

    lv_obj_set_style_radius(button, 18, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_color(button, lv_color_hex(0x171C24), LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(button, LV_OPA_COVER, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_border_width(button, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
    lv_obj_set_style_shadow_width(button, 0, LV_PART_MAIN | LV_STATE_DEFAULT);
}

void ui_squareline_theme_apply_runtime(void)
{
    /* Keep WatchFace colors from the SquareLine export. */
    ui_squareline_theme_apply_screen(ui_Launcher);
    ui_squareline_theme_apply_screen(ui_Notification);
    ui_squareline_theme_apply_screen(ui_Settings);
    ui_squareline_theme_apply_screen(ui_XiaoZhi);
    ui_squareline_theme_apply_screen(ui_Music);
    ui_squareline_theme_apply_screen(ui_Recorder);
    ui_squareline_theme_apply_screen(ui_Boot);

    ui_squareline_theme_apply_launcher_button(ui_btnxiaozhi);
    ui_squareline_theme_apply_launcher_button(ui_btnrecorder);
    ui_squareline_theme_apply_launcher_button(ui_btnmusic);
    ui_squareline_theme_apply_launcher_button(ui_btnabout);
    ui_squareline_theme_apply_launcher_button(ui_btndiagnostics);
    ui_squareline_theme_apply_launcher_button(ui_btnsettings);
}
