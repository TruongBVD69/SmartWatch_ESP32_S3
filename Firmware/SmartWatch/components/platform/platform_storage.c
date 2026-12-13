#include "platform_storage.h"

#include "esp_vfs_fat.h"
#include "smartwatch_board.h"

esp_err_t platform_storage_sd_mount(void) { return smartwatch_board_sdcard_mount(); }
esp_err_t platform_storage_sd_unmount(void) { return smartwatch_board_sdcard_unmount(); }

esp_err_t platform_storage_sd_free_bytes(uint64_t *free_bytes)
{
    uint64_t total_bytes;
    return esp_vfs_fat_info("/sdcard", &total_bytes, free_bytes);
}
