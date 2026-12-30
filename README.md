# HueMixLink-EInkDisplay

HueMix-Link plugin and ESP32 firmware for a **Waveshare 7.5" (B) V2 800×480 3-color (Black/White/Red)** e-Ink status dashboard.

## Features

- **Low-churn HueMix-Link Dashboard**:
  - Header with 3-color calendar icon, current date, and last-updated timestamp.
  - Full-width **RED** Door Left Open alert ribbon when any door stays open past your configured threshold (with `(+N)` count for multiple open doors).
  - **Battery Watch**: Lists low batteries (`< 30%` by default) in **RED** with device-type icons and fill bars, or shows the lowest healthy devices when all are healthy.
  - **Hue Sunset**: Today's sunset time from your Hue Bridge with a 3-color sunset graphic.
  - **Updates**: Tracks available HueMix-Link Core, Plugin, and Device OTA updates.
  - **System Info**: Total paired devices, server uptime, online gateways, and Hue Bridge connection status.
- **Deep Sleep & Clock-Synced Updates**:
  - Aligns wakeups to exact wall-clock boundaries (`15m`, `30m`, `1h`, `2h`, `3h`, `6h`, `12h`, `24h`) with automatic RTC drift calibration.
  - Uses FNV-1a content hashing so unchanged polls return `NO_CHANGE` and skip unnecessary e-Ink refreshes.
- **Security v2 + OTA**: Full HueMix-Link Security v2 pairing/encryption and wireless OTA updates.

## Button Controls (GPIO 14, Active-HIGH with pull-down)

- **Single press**:
  - *Unpaired*: Sends a single `PKT_HELLO` to pair with HueMix-Link.
  - *Paired*: Wakes immediately and forces a dashboard refresh.
- **Double press**: Enters 30-second OTA mode (`PKT_OTA_READY`).
- **Hold 5 seconds**: Factory reset (clears pairing, keys, and cached hash, then reboots to unpaired screen).

## Wiring (ESP32-WROOM-32D → Waveshare 7.5" HAT & Button)

| Pin | ESP32-WROOM-32D | Function |
|-----|-----------------|----------|
| `VCC` | `3V3` | 3.3V power input |
| `GND` | `GND` | Ground |
| `DIN` | `GPIO 23` | SPI MOSI |
| `CLK` | `GPIO 18` | SPI SCK |
| `CS` | `GPIO 5` | Chip select |
| `DC` | `GPIO 17` | Data / Command |
| `RST` | `GPIO 16` | Hardware reset |
| `BUSY` | `GPIO 4` | Busy status input |
| `PWR` | `GPIO 25` | HAT power enable |
| `BTN` | `GPIO 14` | Button to `3V3` with pull-down to `GND` |

## Building Firmware

```bash
cd esp-firmware
pio run

# Build & copy renamed OTA release binary to esp-firmware/release/
python3 build_release.py --run --clean

# One-shot Dev OTA upload (requires Developer Mode enabled in HueMix-Link)
pio run -e esp32_eink_display_ota -t upload
```

## Installing Plugin in HueMix-Link

1. Install via **Admin → Plugin Manager** using `https://github.com/Mathimix7/HueMixLink-EInkDisplay`, then restart HueMix-Link.
2. Flash the ESP32 and power it on — it renders the unpaired screen and sleeps.
3. Open **Pairing Mode** in HueMix-Link and press the GPIO 14 button once.
4. Open `/plugins/eink` to rename displays, configure update interval / thresholds, and view the live 800×480 preview.
