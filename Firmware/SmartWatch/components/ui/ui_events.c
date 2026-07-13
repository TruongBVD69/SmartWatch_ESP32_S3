#include "ui_events.h"

#include "ui_sound.h"

esp_err_t ui_events_open_app(app_id_t app_id)
{
    ui_sound_try_play_tap();
    return app_manager_open(app_id, NULL);
}

esp_err_t ui_events_back(void)
{
    ui_sound_try_play_tap();
    return app_manager_back();
}
