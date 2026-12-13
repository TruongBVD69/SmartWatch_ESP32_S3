# The following five lines of boilerplate have to be in your project's
# CMakeLists in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.22)

set(EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/components/platform"
    "${CMAKE_CURRENT_LIST_DIR}/components/platform/smartwatch_board"
    "${CMAKE_CURRENT_LIST_DIR}/components/kernel"
    "${CMAKE_CURRENT_LIST_DIR}/components/services"
    "${CMAKE_CURRENT_LIST_DIR}/components/ui"
    "${CMAKE_CURRENT_LIST_DIR}/components/apps"
    "${CMAKE_CURRENT_LIST_DIR}/components/third_party/avi_player"
    "${CMAKE_CURRENT_LIST_DIR}/components/third_party/esp_lcd_touch_ft3168"
    "${CMAKE_CURRENT_LIST_DIR}/components/third_party/waveshare/bsp/esp32_s3_touch_amoled_2_06"
    "${CMAKE_CURRENT_LIST_DIR}/components/third_party/waveshare/sensor/qmi8658"
    "${CMAKE_CURRENT_LIST_DIR}/components/third_party/waveshare/sensor/pcf85063a"
)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(SmartWatch)

# LVGL's built-in TLSF pool is otherwise emitted as a fixed .bss array in
# scarce internal DRAM.  Keep the deterministic LVGL allocator, but back its
# pool with PSRAM so widgets and their changing label text cannot exhaust the
# 64 KiB internal pool while several application screens are cached.
idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
target_include_directories(${lvgl_lib} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/components/ui/include"
)
target_compile_definitions(${lvgl_lib} PRIVATE
    "LV_MEM_POOL_INCLUDE=\"lvgl_psram.h\""
    "LV_MEM_POOL_ALLOC=smartwatch_lvgl_psram_alloc"
)
# Optimize the shared renderer without changing the rest of the firmware's build mode.
target_compile_options(${lvgl_lib} PRIVATE -O2)

spiffs_create_partition_image(assets assets/assets FLASH_IN_PROJECT)
