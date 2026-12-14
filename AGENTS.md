# SmartWatch ESP32-S3 project notes

This file applies to the whole repository. Read it before changing the firmware and
update it whenever a hardware constraint or product decision changes.

## Project and hardware

- Firmware root: `Firmware/SmartWatch`.
- Board: Waveshare ESP32-S3-Touch-AMOLED-2.06.
- Display: CO5300 AMOLED, 410 x 502 pixels.
- Memory: 8 MB Octal PSRAM at 80 MHz and 32 MB flash.
- Audio: ES8311 speaker and ES7210 microphone. The physical speaker/I2S output is
  mono, 16-bit.
- Storage: microSD. Music is read from `/sdcard/music` and
  `/sdcard/audio/music`; video is read from `/sdcard/video`.
- Keep hardware access behind `components/platform` and services. Do not make apps
  include BSP or vendor-driver headers directly.
- SquareLine-generated files under `components/ui/squareline` must not be edited
  manually. Put application behavior in apps, `ui_events`, or adapter code.

## AMOLED safe area

The real display has rounded/clipped corners. Pixels exist across the nominal
410 x 502 canvas, but controls placed close to any corner can be partly hidden.

- Keep corner controls at least 22 px from the left/right edge.
- Keep the bottom of the lowest interactive row at least 25 px above the bottom
  edge. In LVGL this normally means `LV_ALIGN_BOTTOM_*` with `y <= -25`.
- App Back buttons use `ui_manager_create_back_button()`: a 66 x 54 pill at
  `LV_ALIGN_TOP_LEFT, 22, 4`. Keep this shared component instead of recreating
  Back controls per app.
- Centered headers and decorative backgrounds may extend farther, but important
  icons, text, and touch targets must stay inside the safe area.
- Current references:
  - Shared Back component: `components/ui/ui_manager.c`, size `66 x 54`, offset
    `(22, 4)`.
  - Music bottom controls: bottom offset `-25`.
  - Video bottom control bar: bottom offset `-25`.
- Check new screens on the physical watch; the desktop/LVGL canvas does not show
  the physical corner clipping.

The CO5300 QSPI clock is configurable through `CONFIG_BSP_LCD_QSPI_CLOCK_MHZ`.
The project defaults to 80 MHz for Launcher scroll testing. Verify panel output
on the watch. Use 40 MHz with internal DMA staging for comparison or recovery.
At 40 MHz, direct SPI DMA from PSRAM produced TX underflow during LCD startup
on the watch. Keep LVGL draw buffers in PSRAM and use the SPI driver's internal
DMA staging buffers, with the LCD transaction queue limited to two entries.
The partial RGB565 flush prepares the next strip in a second internal DMA
buffer while SPI transmits the previous one. Keep both strip buffers in
internal RAM and wait for completion before reusing a buffer.
CO5300 write windows must start on even coordinates and span an even number
of pixels in each dimension. Keep strip heights even after subdividing an
LVGL flush area, including for narrow Settings and Launcher updates.
Opaque Launcher and Settings cache strips can bypass composition when no
overlay or pressed row needs to be drawn. Copy their PSRAM rows into the
existing internal DMA strips. Use `bitmap_px_avg` to verify the fast path.
It also fills exposed black rows within those viewports in DMA staging.
`cached_bg_px_avg` counts those rows separately from cached image pixels.
Launcher and Settings lists stop at their content boundaries and keep scroll
momentum within those boundaries.
Target approximately 60 FPS for interactive scrolling and animation across
screens. Use the shared `Display perf` log to compare frame submission cadence
and pixel workload on the watch.

## Product decisions that must not regress

- Do not add app navigation history. `app_manager_back()` intentionally maps an
  app directly to Launcher and Launcher directly to WatchFace.
- Do not automatically disable services when entering or leaving an app.
  Services are long-lived and independent of the foreground UI.
- In particular, never stop BLE when Camera Control is closed. A phone connection
  must remain alive and advertising/reconnection must continue across app changes.
  BLE may only be changed by an explicit user setting or genuine service recovery.
- Media apps check their online manifest when entered and rescan/refresh the local
  list after synchronization completes or fails.
- YouTube searches on demand through a private HTTPS relay. Stream 320 x 200
  MJPEG at 20 FPS with 16 kHz mono PCM into a bounded PSRAM buffer and use the
  Video Player decode and audio pipeline. YouTube playback does not use microSD.
  Search results append in pages in relay order. Support on-demand videos up to
  12 hours and show hours in the playback time when needed.
  YouTube seeking opens a new stream at the selected time. Keep both the default
  and sharper playback profiles bounded and leave local AVI playback usable.
  On an interrupted HTTPS stream, preserve queued packets and reconnect at the
  last fully received media position, skipping the sub-second packet overlap.
  Keep the PCM timeline continuous when the relay omits JPEG frames to fit the
  streaming bandwidth budget.
  Keep the YouTube Data API key on the relay.
  The default relay URL is `https://www.truongbvd-embedded.io.vn`. Configure
  the relay token in the local `sdkconfig` and keep it out of version control.
- Never disable HTTPS certificate or hostname verification to make networking
  appear to work.
- Preserve unrelated changes in the working tree. This project is commonly dirty
  while several firmware features are being developed together.

## RAM and PSRAM rules

The goal is to use the 8 MB PSRAM for large and long-lived data while preserving
internal/DMA RAM for hardware and networking.

- Put file lists, manifests, frame buffers, PCM buffers, LVGL heap/cache, and other
  large non-DMA buffers in PSRAM using `EXT_RAM_BSS_ATTR` or
  `heap_caps_*alloc(..., MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)`.
- I2S, SPI/LCD, SDMMC DMA descriptors/buffers, interrupt state, and other
  latency-sensitive objects must remain in internal/DMA-capable RAM.
- Keep Wi-Fi/LwIP buffers in internal RAM. Allocating them in PSRAM previously
  contributed to LCD SPI DMA underflow while HTTPS was active.
- Keep mbedTLS in internal RAM. Its dynamic buffers are temporary; do not move TLS
  state into PSRAM merely to increase the displayed free-internal value.
- `sdkconfig.defaults` reserves 64 KB internal RAM and sends NimBLE and NVS cache
  allocations to PSRAM.
- Watch `services: Health` logs: `internal`, `largest_internal`, `min_internal`,
  `psram`, and `min_psram`. A falling minimum or largest internal block can reveal
  leaks/fragmentation even when total PSRAM is still high.
- On app exit, stop and join app-owned tasks, delete LVGL timers/queues/streams,
  close files, release SD/UI locks, and free every app-owned allocation.

## Task and watchdog rules

- Every long-running task loop must block or call `vTaskDelay`; never busy-spin.
- Pause paths must yield too. Video previously triggered the task watchdog with
  `video_audio` and `video_decode` running while paused.
- Video resume should consume already-buffered audio immediately instead of
  rebuilding the full startup prebuffer.
- Avoid force-deleting a task running on another core. Signal it to stop, let it
  clean up, and wait with a bounded timeout.
- Do not hold the LVGL lock during network, SD, codec, or other blocking I/O.

## Audio and media formats

- Preferred music format is WAV, PCM signed 16-bit little-endian, mono, 44.1 kHz:

  ```powershell
  ffmpeg -i ".\input.mp3" -c:a pcm_s16le -ar 44100 -ac 1 ".\output.wav"
  ```

- Music currently accepts PCM 16-bit WAV at 8-48 kHz with one or two channels,
  but mono is preferred because the watch has one speaker and uses less SD/I2S
  bandwidth.
- Video audio must be PCM compatible with the AVI player. Prefer mono output for
  the watch. Keep the I2S ring large enough to survive SD reads and visualizer/UI
  work; tiny DMA rings cause audible crackling.
- Large media and frame buffers belong in PSRAM, but actual I2S DMA memory must be
  internal/DMA-capable.

## Media synchronization and TLS

- Service: `components/services/media_sync_service.c`.
- Server configuration: `components/services/Kconfig.projbuild`.
- Current trusted base URL: `https://www.truongbvd-embedded.io.vn`.
- Never print, expose, or commit the configured `SMARTWATCH_MEDIA_API_KEY`.
- The server should ideally return HTTPS download URLs. Firmware currently upgrades
  HTTP to HTTPS only when the hostname exactly matches the configured trusted host;
  do not broaden this to arbitrary hosts.
- Downloads use a `.part` file and rename only after the complete size is received.
  Keep at least 1 MB free on the SD card.
- Important ESP-IDF 6.0.2 TLS settings in both `sdkconfig.defaults` and the active
  `sdkconfig`:

  ```text
  CONFIG_MBEDTLS_INTERNAL_MEM_ALLOC=y
  CONFIG_MBEDTLS_SSL_IN_CONTENT_LEN=16384
  CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN=2048
  CONFIG_MBEDTLS_DYNAMIC_BUFFER=y
  CONFIG_MBEDTLS_CERTIFICATE_BUNDLE=y
  # Hardware SHA/MPI/AES are disabled for the current Cloudflare ECDSA path.
  ```

- Do not reduce `SSL_IN_CONTENT_LEN` to 4096. Cloudflare media responses can contain
  normal TLS records near 16 KB; 4 KB caused `MBEDTLS_ERR_SSL_INVALID_RECORD`
  (`read error -0x7200`) during large WAV downloads.
- Past TLS diagnostics:
  - `-0x2700`: certificate/signature handshake path.
  - `-0x3000`: no matching trusted root/certificate verification failure.
  - `-0x7200`: incoming TLS record did not fit the configured record buffer.
  - `ESP_ERR_INVALID_ARG` after a valid manifest: an HTTP download URL was passed
    to a client configured with an HTTPS certificate.
- `components/services/certs/media_server_leaf.test.pem` and
  `media_tls_self_test()` are temporary diagnostics. Remove the embedded test leaf,
  its CMake entry, and the self-test after real-device downloads are confirmed
  stable. Keep the CA bundle and full verification.

## App-specific regression checks

- Music:
  - The library list must show local WAV files and refresh after online sync.
  - Display names come from the manifest `title` field and are stored as UTF-8 in
    `/sdcard/music/.titles.tsv`; `file_name` remains the ASCII-safe storage key.
  - Keep FATFS API encoding set to UTF-8 and keep `ui_font_vietnamese_18` linked
    for Vietnamese titles. Do not fall back to showing the server filename slug
    when a manifest title exists.
  - The Vietnamese font range must include at least `U+00A0-U+01FF`, combining
    marks, and `U+1E00-U+1EFF`; `ơ` (`U+01A1`) and `ư` (`U+01B0`) are outside
    `U+017F`. Keep `lv_font_montserrat_14` as its fallback for LVGL symbols.
  - Replay `1x` plays each track once and then advances; `2x` plays each track
    twice and then advances; `Forever` repeats the selected track until manual
    Next/Previous or app exit. Auto-next wraps the last track to the first.
  - Volume controls and all replay modes must remain functional.
  - Visualizer work must not starve I2S or the UI.
  - Back and the bottom control row must respect the AMOLED safe area above.
- Video:
  - Reserve its audio worker before opening the I2S ring and keep the PCM
    stream backing storage explicitly in PSRAM.
  - Display names come from the manifest `title` field and are stored as UTF-8 in
    `/sdcard/video/.titles.tsv`; use the ASCII `file_name` only as the storage key.
  - Both the video list and playback title must use `ui_font_vietnamese_18`.
  - Pause must be immediate; resume must also be immediate.
  - Repeated pause/resume must not trigger the watchdog.
  - BOOT/Back during playback must stop playback cleanly before navigating.
  - Check `Video perf` counters, audio buffer occupancy, DMA free memory, and
    `largest_dma` when diagnosing drops or crackling.
- Camera Control/BLE:
  - Closing the app must not disconnect the phone or stop BLE advertising.
  - Reopening the app must use the existing BLE service/connection state.
- Recorder:
  - Saves PCM 16-bit, mono, 16 kHz WAV files in `/sdcard/recordings`.
  - The app includes a recording library with row selection, Play/Pause,
    Previous/Next, and delete. A completed recording must trigger a rescan so it
    appears without reopening the app.
  - Playback accepts PCM 16-bit mono/stereo WAV at 8-48 kHz and uses a PSRAM PCM
    transfer buffer. Recording, playback, delete, and directory scans must remain
    serialized through the SD lock; do not start scan and audio worker tasks at
    the same time.
  - File names use RTC time (`REC_YYYYMMDD_HHMMSS.wav`) with a collision suffix;
    a numbered fallback is used if RTC time is unavailable.
  - The PCM transfer buffer must remain in PSRAM. The I2S driver owns its internal
    DMA buffers.
  - Keep the SD lock for the whole recording so media sync/playback cannot corrupt
    the open WAV file.
  - Stop recording, rewrite the 44-byte WAV header, close the file, stop the codec,
    and release the SD lock before leaving the app.
  - Back while recording requests a clean stop/save before navigating.
  - The waveform/level UI reads a small synchronized snapshot; the recorder task
    must never call LVGL directly.

## Build and verification

- Current toolchain is ESP-IDF 6.0.2 at `C:\esp\v6.0.2\esp-idf` with tools under
  `C:\Espressif\tools`.
- From an exported ESP-IDF PowerShell, build with:

  ```powershell
  cd Firmware\SmartWatch
  idf.py build
  ```

- The app binary is `Firmware/SmartWatch/build/SmartWatch.bin`; the app partition
  starts at `0x60000`.
- `tools/fast_flash.ps1 -Port COM3` builds and selects app-only or full flashing
  depending on whether assets changed.
- When changing Kconfig values, update `sdkconfig.defaults` for reproducibility and
  the active `sdkconfig` for the current build. Verify the generated value in
  `build/config/sdkconfig.h`.
- Before handing off firmware:
  1. Run `idf.py build`.
  2. Run `git diff --check`.
  3. Confirm the expected macro/configuration in `build/config/sdkconfig.h`.
  4. Report the absolute/clickable `SmartWatch.bin` path and its SHA-256.
  5. Do not flash hardware unless the user explicitly asks.
