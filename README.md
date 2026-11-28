# Weather Station

E-ink weather display: a Seeed Studio XIAO 7.5" ePaper Panel (XIAO ESP32-C3, 800x480) that shows the
forecast from a WeatherFlow Tempest station, then deep-sleeps between updates.

## Status
Rewrite in progress. The original firmware's source was lost; this project replaces it, adding a
primary + secondary Wi-Fi network. Device facts are in `docs/DEVICE-NOTES.txt` (also stored on the
device itself at flash 0x290000).

## Remote layouts (Home Assistant)
Set `DISPLAY_URL` in `secrets.h` and the panel draws a JSON layout fetched on every wake, so the
layout and data can change without reflashing. See `docs/LAYOUT.md`, the example
`examples/weather-layout.json`, the Home Assistant template `examples/home-assistant/eink_display.yaml`,
and preview any layout with `python3 tools/preview_layout.py layout.json preview.png`.

## Setup
1. `cp include/secrets.example.h include/secrets.h` and fill in Wi-Fi (primary + optional secondary),
   Tempest details, and the refresh interval (`REFRESH_MINUTES`, default 15; `RETRY_MINUTES` after a failure).
2. Put the board in download mode: hold **B**, tap **R**, release **B** (it deep-sleeps otherwise).
3. `pio run -t upload`

## Restore the original firmware
`backup/` holds the full 4 MB flash image read on 2026-11-27 (not in git: it contains credentials).
`esptool --port <port> --before usb-reset write-flash 0 backup/<your-backup>.bin`
