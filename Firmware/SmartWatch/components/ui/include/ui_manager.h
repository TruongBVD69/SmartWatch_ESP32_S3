#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "lvgl.h"

esp_err_t ui_init(void);
esp_err_t ui_manager_show_boot_screen(const char *text, uint32_t fade_in_ms);
bool ui_manager_lock(uint32_t timeout_ms);
void ui_manager_unlock(void);
lv_obj_t *ui_manager_create_screen(void);
lv_obj_t *ui_manager_create_back_button(lv_obj_t *parent, lv_event_cb_t callback,
                                        void *user_data);
