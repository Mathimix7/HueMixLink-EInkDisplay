# HueMixLink-EInkDisplay

HueMix-Link plugin and ESP32 firmware for a **Waveshare 7.5" (B) V2 800×480 3-color (Black/White/Red)** e-Ink display device.

## Project Structure

```
HueMixLink-EInkDisplay/
├── plugin.json                        # HueMix-Link plugin manifest
├── eink_display/                      # Python plugin package
│   ├── __init__.py
│   ├── plugin.py                      # Plugin lifecycle, ESP-NOW packet routing, Flask blueprint
│   ├── templates/
│   │   └── eink_display.html          # Dashboard UI
│   └── static/
│       └── js/
│           └── eink_display.js
└── esp-firmware/                      # PlatformIO ESP32 firmware
    ├── platformio.ini                 # Standard + Dev OTA environments
    ├── build_release.py               # Release binary builder/renamer
    ├── dev_ota_upload.py              # One-shot Dev OTA uploader
    ├── include/
    │   ├── HueMixLink.h               # HueMix-Link v3 protocol definitions
    │   ├── sec*.h                     # Security v2 crypto & pairing headers
    │   ├── pins.h                     # ESP32-WROOM-32D -> Waveshare 7.5" pins
    │   └── epd7in5bc.h                # 7.5" 3-color e-Paper driver (Adafruit_GFX)
    └── src/
        ├── eink_display.cpp           # Main ESP32 firmware (ESP-NOW, Security v2, OTA, e-Ink)
        └── sec_*.cpp                  # Security v2 implementation
```

## Wiring (ESP32-WROOM-32D → Waveshare 7.5" HAT)

| Waveshare Pin | ESP32-WROOM-32D | Function |
|---------------|-----------------|----------|
| `VCC`         | `3V3`           | 3.3V power input |
| `GND`         | `GND`           | Ground |
| `DIN`         | `GPIO 23`       | SPI MOSI |
| `CLK`         | `GPIO 18`       | SPI SCK |
| `CS`          | `GPIO 5`        | Chip select |
| `DC`          | `GPIO 17`       | Data / Command |
| `RST`         | `GPIO 16`       | Hardware reset |
| `BUSY`        | `GPIO 4`        | Busy status input |
| `PWR`         | `GPIO 25`       | HAT power enable |

## Building Firmware

```bash
cd esp-firmware
pio run

# Build & copy renamed release binary to esp-firmware/release/
python3 build_release.py --run --clean

# One-shot Dev OTA upload (requires Developer Mode enabled in HueMix-Link)
pio run -e esp32_eink_display_ota -t upload
```

## Installing Plugin in HueMix-Link

1. Install via **Admin → Plugin Manager** using this repository URL, or copy `eink_display/` into `HueMix-Link-V3/python/plugins/eink_display/` and register `plugin.json` in `python/data/plugins.json`.
2. Restart HueMix-Link.
3. Power on the ESP32 — it broadcasts an unpaired `PKT_HELLO` and appears in HueMix-Link's pairing UI as **e-Ink Display**.
4. Open `/plugins/eink` to view paired displays and push messages or clear the screen.
