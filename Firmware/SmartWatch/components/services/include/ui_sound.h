#pragma once

typedef enum {
    UI_SOUND_BOOT,
    UI_SOUND_TAP,
    UI_SOUND_MAX
} ui_sound_t;

void ui_sound_play(ui_sound_t sound);
void ui_sound_play_boot(void);
void ui_sound_try_play_tap(void);
void ui_sound_stop(void);
