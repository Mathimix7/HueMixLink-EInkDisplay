/*
  HUEMIXLINK V3 - E-INK DISPLAY
  ESP32-WROOM-32D + Waveshare 7.5" (B) V2 800x480 3-Color e-Paper
  Plugin device: ESP-NOW (Security v2 + v1 fallback), Deep Sleep,
  GPIO 14 Button (Single=Pair/Refresh, Double=30s OTA, 5s Hold=Factory Reset),
  Editorial 3-Color HueMix-Link Dashboard.
*/

#include "HueMixLink.h"
#include "sec_device.h"
#include "pins.h"
#include "epd7in5bc.h"

#include <Arduino.h>
#include <Preferences.h>
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <esp_mac.h>
#include <driver/rtc_io.h>
#include <mbedtls/sha256.h>
#include <sys/time.h>
#include <time.h>
#include <math.h>

#include "eink_fonts.h"

// --- Plugin Constants ---
#define DEV_PLUGIN_MARKER         0xFE
#define EINK_DISPLAY_DEVICE_TYPE  0
#define PKT_EINK_DISPLAY          0x5A

// d0bd5e60-4722-4c47-a7ff-000244a8be4d
static const uint8_t PLUGIN_UUID[16] = {
    0xd0, 0xbd, 0x5e, 0x60, 0x47, 0x22, 0x4c, 0x47,
    0xa7, 0xff, 0x00, 0x02, 0x44, 0xa8, 0xbe, 0x4d
};

// Subtypes for PKT_EINK_DISPLAY (0x5A)
#define EINK_SUBTYPE_MESSAGE    0x01
#define EINK_SUBTYPE_CLEAR      0x02
#define EINK_SUBTYPE_REQUEST    0x03
#define EINK_SUBTYPE_DASHBOARD  0x04
#define EINK_SUBTYPE_NO_CHANGE  0x05

// Request flags
#define EINK_REQ_FLAG_FORCE     0x01
#define EINK_REQ_FLAG_BUTTON    0x02

// Dashboard flags
#define EINK_DASH_BRIDGE_OK     0x01
#define EINK_DASH_FORCE_RENDER  0x02
#define EINK_DASH_DOOR_ALERT    0x04
#define EINK_DASH_CORE_UPD      0x08
#define EINK_DASH_PLUGIN_UPD    0x10
#define EINK_DASH_DEV_OTA       0x20
#define EINK_DASH_HAS_SUNSET    0x40

// Battery device types
#define EINK_BAT_TYPE_BUTTON    0
#define EINK_BAT_TYPE_REMOTE    1
#define EINK_BAT_TYPE_MOTION    2
#define EINK_BAT_TYPE_DOOR      3
#define EINK_BAT_TYPE_D12       4
#define EINK_BAT_TYPE_OTHER     5

#define MAX_TITLE_LEN           32
#define MAX_BODY_LEN            140
#define MAX_BAT_ITEMS           6

// --- Timing (matching all other HueMix-Link devices) ---
#define ACK_TIMEOUT_MS          75UL
#define POLL_RESPONSE_WAIT_MS   5000UL
#define IDLE_SLEEP_DELAY_MS     2500UL
#define DOUBLE_TAP_WINDOW_MS    1000UL
#define SINGLE_PRESS_DELAY_MS   500UL
#define FACTORY_RESET_HOLD_MS   5000UL
#define OTA_NOTIFY_WAIT_MS      30000UL
#define OTA_CHUNK_TIMEOUT_MS    30000UL
#define OTA_OVERALL_TIMEOUT_MS  600000UL
#define DEFAULT_REFRESH_MIN     60

#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "4.0.0"
#endif

// --- Packed Binary Dashboard Payloads ---
#pragma pack(push, 1)
struct EinkBatItem {
    uint8_t dev_type;
    uint8_t percent;
    char    name[22];
};

struct EinkDashboardPayload {
    uint8_t  subtype;              // 0x04
    uint8_t  proto_ver;            // 1
    uint32_t content_hash;
    uint16_t refresh_interval_min;
    uint8_t  flags;
    uint8_t  total_devices;
    uint8_t  gateways_online;
    uint8_t  gateways_total;
    uint8_t  low_bat_threshold;
    uint8_t  low_bat_total_count;
    uint8_t  healthy_bat_count;
    uint8_t  bat_item_count;
    uint8_t  plugin_update_count;
    uint8_t  device_ota_count;
    uint16_t door_open_minutes;
    uint32_t server_uptime_sec;
    char     date_str[20];
    char     updated_str[8];
    char     sunset_str[8];
    char     door_alert_name[24];
    char     core_ver_str[20];
    char     plugin_upd_str[24];
    char     device_ota_str[24];
    char     next_healthy_str[28];
    EinkBatItem bat_items[MAX_BAT_ITEMS];
    uint32_t server_local_epoch;
};

struct EinkNoChangePayload {
    uint8_t  subtype;              // 0x05
    uint16_t refresh_interval_min;
    uint32_t content_hash;
    uint32_t server_local_epoch;
};
#pragma pack(pop)

static_assert(sizeof(EinkBatItem) == 24, "EinkBatItem size mismatch");
static_assert(sizeof(EinkDashboardPayload) == 328, "EinkDashboardPayload size mismatch");
static_assert(sizeof(EinkNoChangePayload) == 11, "EinkNoChangePayload size mismatch");

// --- RTC Clock Sync & Drift Calibration (matches temperature_sensor_battery.cpp) ---
RTC_DATA_ATTR bool     rtc_timeSynced = false;
RTC_DATA_ATTR uint32_t rtc_lastSyncEpoch = 0;
RTC_DATA_ATTR float    rtc_driftScale = 1.0f;
RTC_DATA_ATTR bool     rtc_driftCalibrated = false;

#define RTC_DRIFT_SCALE_MIN       0.92f
#define RTC_DRIFT_SCALE_MAX       1.08f
#define RTC_DRIFT_EWMA_ALPHA      0.30f
#define RTC_DRIFT_MIN_ELAPSED_SEC 300
#define RTC_DRIFT_MAX_ELAPSED_SEC 86400

static float getSanitizedDriftScale() {
    if (isnan(rtc_driftScale) || rtc_driftScale < RTC_DRIFT_SCALE_MIN || rtc_driftScale > RTC_DRIFT_SCALE_MAX) {
        rtc_driftScale = 1.0f;
    }
    return rtc_driftScale;
}

static time_t getEstimatedEpoch() {
    time_t rawNow = time(nullptr);
    if (!rtc_timeSynced || rtc_lastSyncEpoch == 0 || rawNow < static_cast<time_t>(rtc_lastSyncEpoch)) {
        return rawNow;
    }
    float driftScale = getSanitizedDriftScale();
    double dtRtc = static_cast<double>(rawNow - static_cast<time_t>(rtc_lastSyncEpoch));
    return static_cast<time_t>(rtc_lastSyncEpoch) + static_cast<time_t>(llround(dtRtc / static_cast<double>(driftScale)));
}

static uint32_t getGraceSeconds(uint32_t interval) {
    uint32_t grace = (interval * 5UL) / 100UL;
    if (grace < 60UL) grace = 60UL;
    if (grace > interval / 4UL) grace = interval / 4UL;
    return grace;
}

static void syncClockFromServer(uint32_t epochSeconds) {
    if (epochSeconds < 1700000000UL) return;

    if (rtc_timeSynced && rtc_lastSyncEpoch != 0 && epochSeconds > rtc_lastSyncEpoch) {
        struct timeval tvNow;
        gettimeofday(&tvNow, nullptr);
        double rtcElapsed = (static_cast<double>(tvNow.tv_sec) + static_cast<double>(tvNow.tv_usec) * 1e-6)
                            - static_cast<double>(rtc_lastSyncEpoch);
        double actualElapsed = static_cast<double>(epochSeconds - rtc_lastSyncEpoch);
        if (actualElapsed >= RTC_DRIFT_MIN_ELAPSED_SEC && actualElapsed <= RTC_DRIFT_MAX_ELAPSED_SEC && rtcElapsed > 0.0) {
            float measuredScale = static_cast<float>(rtcElapsed / actualElapsed);
            if (measuredScale >= RTC_DRIFT_SCALE_MIN && measuredScale <= RTC_DRIFT_SCALE_MAX) {
                if (!rtc_driftCalibrated) {
                    rtc_driftScale = measuredScale;
                    rtc_driftCalibrated = true;
                } else {
                    float cur = getSanitizedDriftScale();
                    rtc_driftScale = RTC_DRIFT_EWMA_ALPHA * measuredScale + (1.0f - RTC_DRIFT_EWMA_ALPHA) * cur;
                }
                if (rtc_driftScale < RTC_DRIFT_SCALE_MIN) rtc_driftScale = RTC_DRIFT_SCALE_MIN;
                if (rtc_driftScale > RTC_DRIFT_SCALE_MAX) rtc_driftScale = RTC_DRIFT_SCALE_MAX;
                Serial.printf("[CLOCK] Drift calibrated: rtc=%.2fs actual=%.0fs measured=%.5f scale=%.5f\n",
                              rtcElapsed, actualElapsed, measuredScale, rtc_driftScale);
            }
        }
    }

    struct timeval tv;
    tv.tv_sec = static_cast<time_t>(epochSeconds);
    tv.tv_usec = 0;
    settimeofday(&tv, nullptr);
    rtc_lastSyncEpoch = epochSeconds;
    rtc_timeSynced = true;
}

// --- Display & Storage ---
Epd7in5bc display(
    EPD_CS_PIN,
    EPD_DC_PIN,
    EPD_RST_PIN,
    EPD_BUSY_PIN,
    EPD_PWR_PIN,
    EPD_SCK_PIN,
    EPD_MOSI_PIN);
bool displayInitialized = false;

Preferences prefs;
uint32_t HOME_ID = 0;
uint32_t lastRenderedHash = 0;
uint16_t refreshIntervalMin = DEFAULT_REFRESH_MIN;
Payload_GatewayList gateways;
SecPairingState secState;
SecCounter secCounter;
uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

// Pairing & poll state
bool pairRequested = false;
unsigned long pairRequestTime = 0;
bool waitingForPollReply = false;
unsigned long pollSentTime = 0;
unsigned long lastActivityMs = 0;
volatile bool pendingUpgradeHello = false;
volatile bool ackReceived = false;
volatile bool pendingPairPoll = false;
volatile bool pendingRenderDashboard = false;
volatile bool pendingRenderMessage = false;
volatile bool pendingClearScreen = false;
volatile bool pollDoneNoChange = false;

// Button state (GPIO 14, active-HIGH)
bool wakeupFromReset = false;
unsigned long lastResetPressMs = 0;
uint8_t resetTapCount = 0;
unsigned long pendingSinglePressMs = 0;
bool pendingSinglePress = false;

// Dashboard & fallback message state
EinkDashboardPayload currentDash;
struct DisplayMessage {
    char title[MAX_TITLE_LEN + 1];
    char body[MAX_BODY_LEN + 1];
    bool accentRed;
    bool valid;
};
DisplayMessage currentMsg = {"", "", false, false};

// --- OTA State Machine ---
enum OtaState { OTA_IDLE, OTA_WAITING_NOTIFY, OTA_RECEIVING, OTA_VALIDATING, OTA_COMPLETE };
OtaState otaState = OTA_IDLE;
bool otaMode = false;
unsigned long otaWakeTime = 0;
const esp_partition_t* update_partition = nullptr;
esp_ota_handle_t update_handle = 0;
mbedtls_sha256_context sha256_ctx;
uint32_t expected_firmware_size = 0;
uint32_t received_bytes = 0;
uint16_t expected_chunk_index = 0;
uint8_t expected_sha256[32];
unsigned long last_ota_activity = 0;

// ── Helpers ──────────────────────────────────────────────────────

static void getMyMac(uint8_t mac[6]) {
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
}

static String getMacString() {
    uint8_t mac[6];
    getMyMac(mac);
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(buf);
}

static void safeCopyStr(char* dst, size_t dstSize, const char* src, size_t srcMax) {
    size_t n = strnlen(src, srcMax);
    if (n >= dstSize) n = dstSize - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static bool ensureDisplayReady() {
    if (!displayInitialized) {
        displayInitialized = display.begin();
    }
    return displayInitialized;
}

static void saveGateways() {
    prefs.putBytes("gw", &gateways, sizeof(gateways));
}

static void ensurePeer(const uint8_t* mac) {
    if (!esp_now_is_peer_exist(mac)) {
        esp_now_peer_info_t p = {};
        memcpy(p.peer_addr, mac, 6);
        p.channel = HUEMIXLINK_CHANNEL;
        p.encrypt = false;
        esp_now_add_peer(&p);
    }
}

static void addGateway(const uint8_t* mac) {
    for (int i = 0; i < gateways.count; i++) {
        if (memcmp(gateways.macs[i], mac, 6) == 0) return;
    }
    if (gateways.count < MAX_GATEWAYS) {
        memcpy(gateways.macs[gateways.count], mac, 6);
        gateways.count++;
        saveGateways();
    }
}

static void mergeGatewayList(const Payload_GatewayList& rxList) {
    if (rxList.count == 0 || rxList.count > MAX_GATEWAYS) return;
    Payload_GatewayList newList;
    newList.count = 0;
    for (int i = 0; i < gateways.count && newList.count < MAX_GATEWAYS; i++) {
        for (int j = 0; j < rxList.count; j++) {
            if (memcmp(gateways.macs[i], rxList.macs[j], 6) == 0) {
                memcpy(newList.macs[newList.count++], gateways.macs[i], 6);
                break;
            }
        }
    }
    for (int i = 0; i < rxList.count && newList.count < MAX_GATEWAYS; i++) {
        bool isNew = true;
        for (int j = 0; j < newList.count; j++) {
            if (memcmp(rxList.macs[i], newList.macs[j], 6) == 0) {
                isNew = false;
                break;
            }
        }
        if (isNew) {
            memcpy(newList.macs[newList.count++], rxList.macs[i], 6);
        }
    }
    gateways = newList;
    saveGateways();
}

static bool sendToFirstGateway(const uint8_t* data, size_t len, bool waitAck) {
    int successIdx = -1;
    for (int i = 0; i < gateways.count; i++) {
        ensurePeer(gateways.macs[i]);
        ackReceived = false;
        if (esp_now_send(gateways.macs[i], data, len) == ESP_OK) {
            if (!waitAck) {
                successIdx = i;
                break;
            }
            unsigned long start = millis();
            while (millis() - start < ACK_TIMEOUT_MS && !ackReceived) {
                delay(1);
            }
            if (ackReceived) {
                successIdx = i;
                break;
            }
        }
    }
    if (successIdx > 0) {
        uint8_t tmp[6];
        memcpy(tmp, gateways.macs[successIdx], 6);
        for (int j = successIdx; j > 0; j--) {
            memcpy(gateways.macs[j], gateways.macs[j - 1], 6);
        }
        memcpy(gateways.macs[0], tmp, 6);
        saveGateways();
    }
    return successIdx >= 0;
}

static void goToDeepSleep() {
    sec_counter_prepare_sleep(&secCounter);

    uint16_t mins = refreshIntervalMin;
    if (mins < 5) mins = 5;
    if (mins > 1440) mins = 1440;

    if (HOME_ID != 0) {
        uint32_t intervalSec = static_cast<uint32_t>(mins) * 60UL;
        uint32_t sleepSeconds = intervalSec;
        if (rtc_timeSynced) {
            time_t now = getEstimatedEpoch();
            uint32_t secondsSinceBoundary = static_cast<uint32_t>(now % intervalSec);
            sleepSeconds = intervalSec - secondsSinceBoundary;
            uint32_t graceSecs = getGraceSeconds(intervalSec);
            if (sleepSeconds <= graceSecs) {
                sleepSeconds += intervalSec;
            }
        }
        float driftScale = getSanitizedDriftScale();
        uint64_t sleepUs = static_cast<uint64_t>(llround(static_cast<double>(sleepSeconds) * static_cast<double>(driftScale) * 1000000.0));
        if (sleepUs < 1000000ULL) sleepUs = 1000000ULL;

        esp_sleep_enable_timer_wakeup(sleepUs);
        Serial.printf("[SLEEP] Entering deep sleep for %us (aligned=%d, timer=%.2fs, drift=%.5f, + GPIO %d EXT1)\n",
                      sleepSeconds, rtc_timeSynced ? 1 : 0, static_cast<double>(sleepUs) / 1000000.0, driftScale, PIN_RESET);
    } else {
        Serial.printf("[SLEEP] Unpaired: entering deep sleep (GPIO %d EXT1 wake only)\n", PIN_RESET);
    }

    // Wait briefly if button is still held so we don't immediately re-wake
    unsigned long waitStart = millis();
    while (digitalRead(PIN_RESET) == HIGH && (millis() - waitStart) < 2000) {
        delay(10);
    }

    Serial.flush();
    WiFi.mode(WIFI_OFF);
    btStop();

    rtc_gpio_init(static_cast<gpio_num_t>(PIN_RESET));
    rtc_gpio_set_direction(static_cast<gpio_num_t>(PIN_RESET), RTC_GPIO_MODE_INPUT_ONLY);
    rtc_gpio_pullup_dis(static_cast<gpio_num_t>(PIN_RESET));
    rtc_gpio_pulldown_en(static_cast<gpio_num_t>(PIN_RESET));

    esp_sleep_enable_ext1_wakeup((1ULL << PIN_RESET), ESP_EXT1_WAKEUP_ANY_HIGH);
    esp_deep_sleep_start();
}

// ── Vector Icon Helpers (Adafruit_GFX, 3-Color) ──────────────────

static void drawThickHLine(int16_t x, int16_t y, int16_t w, uint16_t color, int16_t t = 2) {
    display.fillRect(x, y, w, t, color);
}

static void drawThickVLine(int16_t x, int16_t y, int16_t h, uint16_t color, int16_t t = 2) {
    display.fillRect(x, y, t, h, color);
}

static void drawCalendarHeaderIcon(int16_t x, int16_t y) {
    // 26x26 crisp 3-color calendar icon (black frame + red header bar + 2 top rings + grid dots)
    // Top binding rings
    display.fillRect(x + 6, y, 3, 6, EPD_BLACK);
    display.fillRect(x + 17, y, 3, 6, EPD_BLACK);
    // Outer rounded frame (26x23)
    display.drawRoundRect(x, y + 3, 26, 23, 3, EPD_BLACK);
    display.drawRoundRect(x + 1, y + 4, 24, 21, 2, EPD_BLACK);
    // Red header band inside top
    display.fillRect(x + 2, y + 5, 22, 6, EPD_RED);
    display.drawFastHLine(x + 2, y + 11, 22, EPD_BLACK);
    // 3x2 date grid squares
    const int16_t cols[3] = {5, 11, 17};
    const int16_t rows[2] = {14, 19};
    for (int r = 0; r < 2; r++) {
        for (int c = 0; c < 3; c++) {
            display.fillRect(x + cols[c], y + rows[r], 3, 3, EPD_BLACK);
        }
    }
}

static void drawClockIcon(int16_t cx, int16_t cy, int16_t r, uint16_t color) {
    display.drawCircle(cx, cy, r, color);
    display.drawCircle(cx, cy, r - 1, color);
    display.fillRect(cx - 1, cy - r + 3, 2, r - 2, color);
    display.fillRect(cx, cy, r - 3, 2, color);
}

static void drawOpenDoorIcon(int16_t x, int16_t y, uint16_t color) {
    // 22x22 open door icon
    display.fillRect(x, y + 20, 22, 2, color);
    display.drawRect(x + 2, y + 1, 12, 20, color);
    display.drawRect(x + 3, y + 2, 10, 18, color);
    display.fillRect(x + 14, y + 4, 6, 2, color);
    display.fillRect(x + 18, y + 4, 2, 17, color);
    display.fillCircle(x + 11, y + 11, 1, color);
}

static void drawBatteryHeaderIcon(int16_t x, int16_t y, uint16_t color, bool low) {
    display.drawRoundRect(x, y, 24, 14, 2, color);
    display.drawRoundRect(x + 1, y + 1, 22, 12, 1, color);
    display.fillRect(x + 24, y + 4, 3, 6, color);
    display.fillRect(x + 4, y + 4, low ? 5 : 13, 6, color);
}

static void drawBatteryBar(int16_t x, int16_t y, int16_t w, int16_t h, uint8_t pct, uint16_t color) {
    if (pct > 100) pct = 100;
    display.drawRoundRect(x, y, w, h, 3, color);
    display.drawRoundRect(x + 1, y + 1, w - 2, h - 2, 2, color);
    // Positive terminal tip
    display.fillRect(x + w, y + (h / 4), 4, h / 2, color);
    // Fill bar
    int16_t innerW = w - 6;
    int16_t fillW = (innerW * pct) / 100;
    if (pct > 0 && fillW < 4) fillW = 4;
    if (fillW > 0) {
        display.fillRect(x + 3, y + 3, fillW, h - 6, color);
    }
}

static void drawDeviceTypeIcon(int16_t x, int16_t y, uint8_t devType, uint16_t color) {
    // 24x24 bounding box, crisp 2px strokes
    switch (devType) {
        case EINK_BAT_TYPE_MOTION: {
            int16_t cx = x + 12, cy = y + 12;
            display.fillCircle(cx, cy, 3, color);
            display.drawCircle(cx, cy, 7, color);
            display.drawCircle(cx, cy, 8, color);
            display.drawCircle(cx, cy, 11, color);
            // Mask top/bottom arcs to look like horizontal waves
            display.fillRect(cx - 5, y, 11, 6, EPD_WHITE);
            display.fillRect(cx - 5, y + 18, 11, 6, EPD_WHITE);
            break;
        }
        case EINK_BAT_TYPE_DOOR: {
            display.drawRoundRect(x + 4, y + 1, 16, 22, 2, color);
            display.drawRoundRect(x + 5, y + 2, 14, 20, 1, color);
            display.fillCircle(x + 16, y + 12, 2, color);
            break;
        }
        case EINK_BAT_TYPE_REMOTE: {
            display.drawRoundRect(x + 5, y + 1, 14, 22, 3, color);
            display.drawRoundRect(x + 6, y + 2, 12, 20, 2, color);
            display.fillCircle(x + 12, y + 8, 2, color);
            display.fillCircle(x + 12, y + 16, 2, color);
            break;
        }
        case EINK_BAT_TYPE_D12: {
            int16_t cx = x + 12;
            display.drawTriangle(cx, y + 2, x + 2, y + 20, x + 22, y + 20, color);
            display.drawTriangle(cx, y + 4, x + 4, y + 19, x + 20, y + 19, color);
            break;
        }
        case EINK_BAT_TYPE_BUTTON:
        default: {
            display.drawRoundRect(x + 2, y + 2, 20, 20, 4, color);
            display.drawRoundRect(x + 3, y + 3, 18, 18, 3, color);
            display.drawCircle(x + 12, y + 12, 4, color);
            display.drawCircle(x + 12, y + 12, 3, color);
            break;
        }
    }
}

static void drawSunsetIcon(int16_t cx, int16_t horizonY) {
    // Red half-sun above horizon
    display.fillCircle(cx, horizonY, 20, EPD_RED);
    display.drawCircle(cx, horizonY, 20, EPD_BLACK);
    display.drawCircle(cx, horizonY, 19, EPD_BLACK);
    // Mask lower half of circle below horizon
    display.fillRect(cx - 24, horizonY, 49, 24, EPD_WHITE);
    // Thick horizon line
    display.fillRect(cx - 32, horizonY, 65, 3, EPD_BLACK);
    // Sun rays
    display.fillRect(cx - 1, horizonY - 33, 3, 9, EPD_BLACK);
    for (int16_t off = 0; off <= 1; off++) {
        display.drawLine(cx - 24 + off, horizonY - 24, cx - 17 + off, horizonY - 17, EPD_BLACK);
        display.drawLine(cx + 24 - off, horizonY - 24, cx + 17 - off, horizonY - 17, EPD_BLACK);
    }
    // Downward chevron below horizon
    for (int16_t off = 0; off <= 1; off++) {
        display.drawLine(cx - 8, horizonY + 8 + off, cx, horizonY + 15 + off, EPD_BLACK);
        display.drawLine(cx + 8, horizonY + 8 + off, cx, horizonY + 15 + off, EPD_BLACK);
    }
}

static void drawUpdateIcon(int16_t x, int16_t y, bool hasUpdates) {
    uint16_t c = hasUpdates ? EPD_RED : EPD_BLACK;
    if (hasUpdates) {
        display.fillRect(x + 7, y, 3, 10, c);
        for (int16_t off = 0; off <= 1; off++) {
            display.drawLine(x + 2, y + 6 + off, x + 8, y + 12 + off, c);
            display.drawLine(x + 14, y + 6 + off, x + 8, y + 12 + off, c);
        }
        display.fillRect(x + 1, y + 15, 15, 2, c);
    } else {
        for (int16_t off = 0; off <= 1; off++) {
            display.drawLine(x + 1, y + 8 + off, x + 6, y + 13 + off, c);
            display.drawLine(x + 6, y + 13 + off, x + 15, y + 3 + off, c);
        }
    }
}

// ── 36x36 Bottom Band Icons (1:1 visual scale with 2-line text) ──

static void drawDevicesIcon36(int16_t x, int16_t y, uint16_t color) {
    const int16_t offs[2] = {0, 21};
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            int16_t gx = x + offs[i];
            int16_t gy = y + offs[j];
            display.drawRoundRect(gx, gy, 15, 15, 3, color);
            display.drawRoundRect(gx + 1, gy + 1, 13, 13, 2, color);
        }
    }
    display.fillRect(x + 26, y + 5, 5, 5, color);
}

static void drawUptimeIcon36(int16_t x, int16_t y, uint16_t color) {
    int16_t cx = x + 18, cy = y + 18;
    display.drawCircle(cx, cy, 17, color);
    display.drawCircle(cx, cy, 16, color);
    display.drawCircle(cx, cy, 15, color);
    // 12/3/6/9 ticks
    display.fillRect(cx - 1, cy - 13, 3, 3, color);
    display.fillRect(cx - 1, cy + 11, 3, 3, color);
    display.fillRect(cx - 13, cy - 1, 3, 3, color);
    display.fillRect(cx + 11, cy - 1, 3, 3, color);
    // Bold hands + center hub
    display.fillRect(cx - 1, cy - 10, 3, 11, color);
    display.fillRect(cx, cy - 1, 9, 3, color);
    display.fillCircle(cx, cy, 2, color);
}

static void drawGatewayIcon36(int16_t x, int16_t y, uint16_t color) {
    int16_t cx = x + 18, cy = y + 20;
    // Two bold 3px concentric arcs
    const int16_t radii[6] = {16, 15, 14, 10, 9, 8};
    for (int i = 0; i < 6; i++) {
        display.drawCircle(cx, cy, radii[i], color);
    }
    // Mask outside the upper radio fan wedge
    for (int16_t yy = y; yy < y + 36; yy++) {
        for (int16_t xx = x; xx < x + 36; xx++) {
            int16_t dy = cy - yy;
            int16_t adx = abs(xx - cx);
            if (yy >= cy - 2 || adx * 100 > dy * 115) {
                display.drawPixel(xx, yy, EPD_WHITE);
            }
        }
    }
    // Emitter dot
    display.fillCircle(cx, cy - 2, 3, color);
    // Solid gateway base bar + two white status LEDs
    display.fillRoundRect(x + 2, y + 25, 32, 10, 3, color);
    display.fillRect(x + 8, y + 29, 3, 3, EPD_WHITE);
    display.fillRect(x + 14, y + 29, 3, 3, EPD_WHITE);
}

static void drawBridgeIcon36(int16_t x, int16_t y, uint16_t color) {
    // Authentic Hue Bridge silhouette (35x35 rounded square, 3px border, dead-center push-link ring)
    display.drawRoundRect(x, y, 35, 35, 7, color);
    display.drawRoundRect(x + 1, y + 1, 33, 33, 6, color);
    display.drawRoundRect(x + 2, y + 2, 31, 31, 5, color);
    // 3 subtle status dots symmetrically along top
    display.fillRect(x + 10, y + 5, 2, 2, color);
    display.fillRect(x + 16, y + 5, 3, 2, color);
    display.fillRect(x + 23, y + 5, 2, 2, color);
    // Dead-center push-link ring at (x + 17, y + 17)
    display.drawCircle(x + 17, y + 17, 6, color);
    display.drawCircle(x + 17, y + 17, 5, color);
    display.fillCircle(x + 17, y + 17, 2, color);
}

static void drawRightAlignedText(int16_t rightX, int16_t y, const char* text, const GFXfont* font, uint16_t color) {
    display.setFont(font);
    display.setTextColor(color);
    int16_t x1, y1;
    uint16_t w, h;
    display.getTextBounds(text, 0, y, &x1, &y1, &w, &h);
    display.setCursor(rightX - static_cast<int16_t>(w) - x1, y);
    display.print(text);
}

static void drawTruncatedText(int16_t x, int16_t y, int16_t maxW, const char* text, const GFXfont* font, uint16_t color) {
    display.setFont(font);
    display.setTextColor(color);
    String s(text);
    int16_t x1, y1;
    uint16_t w, h;
    display.getTextBounds(s, x, y, &x1, &y1, &w, &h);
    if (static_cast<int16_t>(w) > maxW) {
        while (s.length() > 1) {
            s.remove(s.length() - 1);
            String cand = s + "...";
            display.getTextBounds(cand, x, y, &x1, &y1, &w, &h);
            if (static_cast<int16_t>(w) <= maxW) {
                s = cand;
                break;
            }
        }
    }
    display.setCursor(x, y);
    display.print(s);
}

static void drawPillRight(int16_t rightX, int16_t centerY, const char* text, const GFXfont* font, uint16_t bgColor, uint16_t fgColor) {
    display.setFont(font);
    int16_t x1, y1;
    uint16_t w, h;
    display.getTextBounds(text, 0, 0, &x1, &y1, &w, &h);
    int16_t padX = 10;
    int16_t padY = 5;
    int16_t boxW = static_cast<int16_t>(w) + padX * 2;
    int16_t boxH = static_cast<int16_t>(h) + padY * 2;
    int16_t boxX = rightX - boxW;
    int16_t boxY = centerY - boxH / 2;
    display.fillRoundRect(boxX, boxY, boxW, boxH, 4, bgColor);
    display.setTextColor(fgColor);
    int16_t baselineY = boxY + padY - y1;
    display.setCursor(boxX + padX - x1, baselineY);
    display.print(text);
}

static String formatUptime(uint32_t sec) {
    char buf[24];
    uint32_t days = sec / 86400UL;
    uint32_t hours = (sec % 86400UL) / 3600UL;
    uint32_t mins = (sec % 3600UL) / 60UL;
    if (days > 0) {
        snprintf(buf, sizeof(buf), "%lud %02luh", static_cast<unsigned long>(days), static_cast<unsigned long>(hours));
    } else if (hours > 0) {
        snprintf(buf, sizeof(buf), "%luh %02lum", static_cast<unsigned long>(hours), static_cast<unsigned long>(mins));
    } else {
        snprintf(buf, sizeof(buf), "%lum", static_cast<unsigned long>(mins));
    }
    return String(buf);
}

static const char* deviceTypeLabel(uint8_t devType) {
    switch (devType) {
        case EINK_BAT_TYPE_BUTTON: return "BUTTON";
        case EINK_BAT_TYPE_REMOTE: return "REMOTE";
        case EINK_BAT_TYPE_MOTION: return "MOTION SENSOR";
        case EINK_BAT_TYPE_DOOR:   return "DOOR SENSOR";
        case EINK_BAT_TYPE_D12:    return "D12 DICE";
        default:                   return "DEVICE";
    }
}

// ── e-Ink Renderers ──────────────────────────────────────────────

static void drawWrappedText(int16_t x, int16_t y, int16_t maxWidth, int16_t lineHeight, const char* text) {
    String remaining(text);
    int16_t curY = y;
    while (remaining.length() > 0 && curY < display.height() - 60) {
        int splitIdx = remaining.length();
        int nlIdx = remaining.indexOf('\n');
        if (nlIdx >= 0) splitIdx = nlIdx;

        String line = remaining.substring(0, splitIdx);
        int16_t x1, y1;
        uint16_t w, h;
        display.getTextBounds(line, x, curY, &x1, &y1, &w, &h);
        while (w > static_cast<uint16_t>(maxWidth) && line.length() > 1) {
            int lastSpace = line.lastIndexOf(' ');
            line = (lastSpace > 0) ? line.substring(0, lastSpace) : line.substring(0, line.length() - 1);
            display.getTextBounds(line, x, curY, &x1, &y1, &w, &h);
        }

        display.setCursor(x, curY);
        display.print(line);
        curY += lineHeight;

        remaining = remaining.substring(line.length());
        remaining.trim();
    }
}

static void renderStatusScreen(const char* headline, const char* body, bool accentRed) {
    if (!ensureDisplayReady()) return;
    const int16_t w = display.width();
    const int16_t h = display.height();

    display.initPanel();
    display.setRotation(0);
    display.fillScreen(EPD_WHITE);

    // Clean framed unpaired / status UI
    display.drawRect(8, 8, w - 16, h - 16, EPD_BLACK);
    display.drawRect(14, 14, w - 28, h - 28, accentRed ? EPD_RED : EPD_BLACK);

    display.fillRect(24, 24, w - 48, 84, accentRed ? EPD_RED : EPD_BLACK);
    display.setFont(&UiFontXl);
    display.setTextColor(EPD_WHITE);
    display.setCursor(44, 83);
    display.print(headline);

    display.setFont(&UiFontMd);
    display.setTextColor(EPD_BLACK);
    drawWrappedText(44, 165, w - 88, 36, body);

    display.drawFastHLine(24, h - 68, w - 48, EPD_BLACK);
    display.setFont(&UiFontSm);
    display.setTextColor(EPD_BLACK);
    display.setCursor(44, h - 36);
    display.printf("MAC: %s   |   v%s   |   %s",
                   getMacString().c_str(),
                   FIRMWARE_VERSION,
                   HOME_ID != 0 ? (sec_device_is_v2(&secState) ? "Paired (v2)" : "Paired (v1)") : "Unpaired");

    display.display();
    display.sleep();
}

static void renderDashboard(const EinkDashboardPayload& d) {
    if (!ensureDisplayReady()) return;
    const int16_t W = display.width();   // 800
    const int16_t H = display.height();  // 480

    const bool bridgeOk    = (d.flags & EINK_DASH_BRIDGE_OK) != 0;
    const bool doorAlert   = (d.flags & EINK_DASH_DOOR_ALERT) != 0;
    const bool hasCoreUpd  = (d.flags & EINK_DASH_CORE_UPD) != 0;
    const bool hasPlugUpd  = (d.flags & EINK_DASH_PLUGIN_UPD) != 0;
    const bool hasDevOta   = (d.flags & EINK_DASH_DEV_OTA) != 0;
    const bool hasSunset   = (d.flags & EINK_DASH_HAS_SUNSET) != 0;
    const bool anyLowBat   = (d.low_bat_total_count > 0);
    const bool anyUpdate   = hasCoreUpd || hasPlugUpd || hasDevOta;

    display.initPanel();
    display.setRotation(0);
    display.fillScreen(EPD_WHITE);

    // ── 1. HEADER BAR (y = 0..60) ────────────────────────────────
    drawCalendarHeaderIcon(28, 17);
    display.setFont(&UiFontLg);
    display.setTextColor(EPD_BLACK);
    display.setCursor(64, 42);
    display.print(d.date_str[0] ? d.date_str : "HueMix-Link");

    char updBuf[24];
    snprintf(updBuf, sizeof(updBuf), "Updated %s", d.updated_str[0] ? d.updated_str : "--:--");
    drawRightAlignedText(W - 28, 38, updBuf, &UiFontSm, EPD_BLACK);
    int16_t ux1, uy1; uint16_t uw, uh;
    display.setFont(&UiFontSm);
    display.getTextBounds(updBuf, 0, 38, &ux1, &uy1, &uw, &uh);
    drawClockIcon(W - 28 - static_cast<int16_t>(uw) - 16, 32, 8, EPD_BLACK);

    drawThickHLine(0, 58, W, EPD_BLACK, 3);

    // ── 2. OPTIONAL FULL-WIDTH RED DOOR ALERT RIBBON ─────────────
    int16_t midTop = 61;
    if (doorAlert) {
        const int16_t ribbonH = 44;
        display.fillRect(0, midTop, W, ribbonH, EPD_RED);
        drawOpenDoorIcon(28, midTop + 11, EPD_WHITE);

        char doorTitle[48];
        snprintf(doorTitle, sizeof(doorTitle), "%s LEFT OPEN", d.door_alert_name[0] ? d.door_alert_name : "DOOR");
        drawTruncatedText(60, midTop + 29, W - 260, doorTitle, &UiFontMd, EPD_WHITE);

        char durBuf[24];
        if (d.door_open_minutes >= 60) {
            snprintf(durBuf, sizeof(durBuf), "OPEN %uh %um", d.door_open_minutes / 60, d.door_open_minutes % 60);
        } else {
            snprintf(durBuf, sizeof(durBuf), "OPEN %u MIN", d.door_open_minutes);
        }
        drawPillRight(W - 28, midTop + ribbonH / 2, durBuf, &UiFontSm, EPD_WHITE, EPD_RED);
        midTop += ribbonH;
    }

    // ── 3. MIDDLE 2-COLUMN OPEN GRID (y = midTop..384) ───────────
    const int16_t bottomY = 384;
    const int16_t splitX  = 472;
    drawThickVLine(splitX, midTop, bottomY - midTop, EPD_BLACK, 2);

    // ── 3A. TOP-LEFT: BATTERY WATCH (#1 PRIORITY) ────────────────
    const int16_t lx = 28;
    const int16_t lRight = splitX - 24;
    int16_t curY = midTop + 26;

    uint16_t batHeadColor = anyLowBat ? EPD_RED : EPD_BLACK;
    drawBatteryHeaderIcon(lx, curY - 13, batHeadColor, anyLowBat);
    display.setFont(&UiFontSm);
    display.setTextColor(batHeadColor);
    display.setCursor(lx + 34, curY);
    if (anyLowBat) {
        display.printf("LOW BATTERIES (< %u%%)", d.low_bat_threshold);
    } else {
        display.print("BATTERY WATCH");
    }

    char batMeta[24];
    if (anyLowBat) {
        snprintf(batMeta, sizeof(batMeta), "%u Device%s", d.low_bat_total_count, d.low_bat_total_count == 1 ? "" : "s");
    } else {
        snprintf(batMeta, sizeof(batMeta), "All healthy");
    }
    drawRightAlignedText(lRight, curY, batMeta, &UiFontSm, batHeadColor);

    curY += 14;
    uint8_t itemCount = d.bat_item_count;
    if (itemCount > MAX_BAT_ITEMS) itemCount = MAX_BAT_ITEMS;

    int16_t availH = (bottomY - 26) - curY;
    int16_t maxRows = (availH >= 230) ? 5 : 4;
    if (itemCount > maxRows) itemCount = maxRows;

    if (itemCount == 0) {
        display.setFont(&UiFontMd);
        display.setTextColor(EPD_BLACK);
        display.setCursor(lx, curY + 46);
        display.print("No battery devices yet");
    } else {
        int16_t rowH = (itemCount <= 4) ? 56 : 45;
        if (rowH * itemCount > availH) rowH = availH / itemCount;

        const int16_t barW = 64;
        const int16_t barX = lRight - 130;
        const int16_t nameMaxW = (barX - 10) - (lx + 36);

        for (uint8_t i = 0; i < itemCount; i++) {
            const EinkBatItem& item = d.bat_items[i];
            bool isLow = (item.percent < d.low_bat_threshold);
            uint16_t rc = isLow ? EPD_RED : EPD_BLACK;

            int16_t rowTop = curY + i * rowH;
            int16_t iconY = rowTop + (rowH - 24) / 2;
            drawDeviceTypeIcon(lx, iconY, item.dev_type, rc);

            // Device name (pixel-clipped) + type sub-label
            drawTruncatedText(lx + 36, rowTop + (rowH >= 50 ? 24 : 21), nameMaxW, item.name, &UiFontMd, EPD_BLACK);

            if (rowH >= 48) {
                display.setFont(&UiFontXs);
                display.setTextColor(rc);
                display.setCursor(lx + 36, rowTop + 42);
                display.print(deviceTypeLabel(item.dev_type));
            }

            // Battery bar + percentage
            drawBatteryBar(barX, rowTop + (rowH - 18) / 2, barW, 18, item.percent, rc);

            char pctStr[8];
            snprintf(pctStr, sizeof(pctStr), "%u%%", item.percent);
            drawRightAlignedText(lRight, rowTop + (rowH / 2) + 7, pctStr, &UiFontMd, rc);

            if (i + 1 < itemCount) {
                display.drawFastHLine(lx, rowTop + rowH - 1, lRight - lx, EPD_BLACK);
            }
        }
    }

    // Subtle battery summary line at bottom of left column
    display.setFont(&UiFontXs);
    display.setTextColor(EPD_BLACK);
    if (d.low_bat_total_count > itemCount) {
        char moreBuf[36];
        snprintf(moreBuf, sizeof(moreBuf), "+%u more low battery device%s",
                 d.low_bat_total_count - itemCount,
                 (d.low_bat_total_count - itemCount) == 1 ? "" : "s");
        display.setTextColor(EPD_RED);
        display.setCursor(lx, bottomY - 10);
        display.print(moreBuf);
    } else if (anyLowBat && d.healthy_bat_count > 0) {
        display.setCursor(lx, bottomY - 10);
        display.printf("%u healthy", d.healthy_bat_count);
        if (d.next_healthy_str[0]) {
            char nextBuf[40];
            snprintf(nextBuf, sizeof(nextBuf), "Next: %s", d.next_healthy_str);
            drawRightAlignedText(lRight, bottomY - 10, nextBuf, &UiFontXs, EPD_BLACK);
        }
    }

    // ── 3B. TOP-RIGHT: SUNSET (NO COUNTDOWN) ─────────────────────
    const int16_t rx = splitX + 26;
    const int16_t rRight = W - 28;
    int16_t rY = midTop + 26;

    display.setFont(&UiFontSm);
    display.setTextColor(EPD_BLACK);
    display.setCursor(rx, rY);
    display.print("SUNSET");
    drawRightAlignedText(rRight, rY, "HUE", &UiFontXs, EPD_BLACK);

    display.setFont(&UiFontXl);
    display.setTextColor(EPD_BLACK);
    display.setCursor(rx, rY + 56);
    display.print((hasSunset && d.sunset_str[0]) ? d.sunset_str : "--:--");

    display.setFont(&UiFontXs);
    display.setTextColor(EPD_BLACK);
    display.setCursor(rx, rY + 80);
    display.print(hasSunset ? "Today's sunset" : "Location not set");

    drawSunsetIcon(rRight - 36, rY + 54);

    int16_t rightMidDivY = rY + 98;
    drawThickHLine(splitX, rightMidDivY, W - splitX, EPD_BLACK, 2);

    // ── 3C. MIDDLE-RIGHT: SOFTWARE & FIRMWARE UPDATES ────────────
    int16_t uY = rightMidDivY + 26;
    drawUpdateIcon(rx, uY - 14, anyUpdate);
    display.setFont(&UiFontSm);
    display.setTextColor(anyUpdate ? EPD_RED : EPD_BLACK);
    display.setCursor(rx + 24, uY);
    display.print("UPDATES");

    int16_t rowStep = (bottomY - (uY + 16)) / 3;
    if (rowStep > 36) rowStep = 36;
    if (rowStep < 26) rowStep = 26;

    int16_t lineY = uY + 32;
    // Core
    display.setFont(&UiFontSm);
    display.setTextColor(EPD_BLACK);
    display.setCursor(rx, lineY);
    display.print("Core");
    if (hasCoreUpd) {
        drawPillRight(rRight, lineY - 5, d.core_ver_str[0] ? d.core_ver_str : "Update", &UiFontXs, EPD_RED, EPD_WHITE);
    } else {
        drawRightAlignedText(rRight, lineY, d.core_ver_str[0] ? d.core_ver_str : "--", &UiFontSm, EPD_BLACK);
    }

    // Plugins
    lineY += rowStep;
    display.setFont(&UiFontSm);
    display.setTextColor(EPD_BLACK);
    display.setCursor(rx, lineY);
    display.print("Plugins");
    if (hasPlugUpd) {
        drawPillRight(rRight, lineY - 5, d.plugin_upd_str[0] ? d.plugin_upd_str : "Update", &UiFontXs, EPD_RED, EPD_WHITE);
    } else {
        drawRightAlignedText(rRight, lineY, d.plugin_upd_str[0] ? d.plugin_upd_str : "All current", &UiFontSm, EPD_BLACK);
    }

    // Devices (OTA)
    lineY += rowStep;
    display.setFont(&UiFontSm);
    display.setTextColor(EPD_BLACK);
    display.setCursor(rx, lineY);
    display.print("Devices");
    if (hasDevOta) {
        drawPillRight(rRight, lineY - 5, d.device_ota_str[0] ? d.device_ota_str : "OTA ready", &UiFontXs, EPD_RED, EPD_WHITE);
    } else {
        drawRightAlignedText(rRight, lineY, d.device_ota_str[0] ? d.device_ota_str : "All current", &UiFontSm, EPD_BLACK);
    }

    // ── 4. FULL-WIDTH BOTTOM BAND: SYSTEM INFO (y = 384..480) ────
    drawThickHLine(0, bottomY, W, EPD_BLACK, 3);

    const int16_t colW    = (W - 40) / 4; // 190px each
    const int16_t baseX   = 24;
    const int16_t iconTop = bottomY + 30; // 36x36 icon: 414..450 (center 432)
    const int16_t labelY  = bottomY + 42; // 13px label baseline
    const int16_t valY    = bottomY + 67; // 20px value baseline

    // Col 1: Total Devices
    int16_t c1 = baseX;
    drawDevicesIcon36(c1, iconTop, EPD_BLACK);
    display.setFont(&UiFontXs);
    display.setTextColor(EPD_BLACK);
    display.setCursor(c1 + 44, labelY);
    display.print("DEVICES");
    display.setFont(&UiFontMd);
    display.setCursor(c1 + 44, valY);
    display.printf("%u Paired", d.total_devices);

    // Col 2: Server Uptime
    int16_t c2 = baseX + colW;
    display.drawFastVLine(c2 - 12, bottomY + 26, 46, EPD_BLACK);
    drawUptimeIcon36(c2, iconTop, EPD_BLACK);
    display.setFont(&UiFontXs);
    display.setTextColor(EPD_BLACK);
    display.setCursor(c2 + 44, labelY);
    display.print("UPTIME");
    display.setFont(&UiFontMd);
    display.setCursor(c2 + 44, valY);
    display.print(formatUptime(d.server_uptime_sec));

    // Col 3: Gateways
    int16_t c3 = baseX + colW * 2;
    display.drawFastVLine(c3 - 12, bottomY + 26, 46, EPD_BLACK);
    bool gwDegraded = (d.gateways_total == 0) || (d.gateways_online < d.gateways_total);
    uint16_t gwColor = gwDegraded ? EPD_RED : EPD_BLACK;
    drawGatewayIcon36(c3, iconTop, gwColor);
    display.setFont(&UiFontXs);
    display.setTextColor(gwColor);
    display.setCursor(c3 + 44, labelY);
    display.print("GATEWAYS");
    display.setFont(&UiFontMd);
    display.setCursor(c3 + 44, valY);
    display.printf("%u/%u Online", d.gateways_online, d.gateways_total);

    // Col 4: Hue Bridge
    int16_t c4 = baseX + colW * 3;
    display.drawFastVLine(c4 - 12, bottomY + 26, 46, EPD_BLACK);
    uint16_t brColor = bridgeOk ? EPD_BLACK : EPD_RED;
    drawBridgeIcon36(c4, iconTop, brColor);
    display.setFont(&UiFontXs);
    display.setTextColor(brColor);
    display.setCursor(c4 + 44, labelY);
    display.print("HUE BRIDGE");
    display.setFont(&UiFontMd);
    display.setCursor(c4 + 44, valY);
    display.print(bridgeOk ? "Connected" : "Offline");

    display.display();
    display.sleep();
}

static void renderClearScreen() {
    if (!ensureDisplayReady()) return;
    display.initPanel();
    display.clear();
    display.sleep();
}

// ── HueMix-Link TX ───────────────────────────────────────────────

static void sendHello() {
    HueMixLinkPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = PKT_HELLO;
    getMyMac(pkt.sourceMAC);

    pkt.payload.raw[0] = DEV_PLUGIN_MARKER;
    pkt.payload.raw[1] = 0;
    memcpy(&pkt.payload.raw[2], PLUGIN_UUID, 16);
    pkt.payload.raw[18] = EINK_DISPLAY_DEVICE_TYPE;

    uint8_t major = 4, minor = 0, patch = 0;
    sscanf(FIRMWARE_VERSION, "%hhu.%hhu.%hhu", &major, &minor, &patch);
    pkt.payload.raw[19] = major;
    pkt.payload.raw[20] = minor;
    pkt.payload.raw[21] = patch;
    pkt.payload.raw[22] = 0; // Platform: ESP32

    if (HOME_ID == 0 || (pairRequested && !sec_device_is_v2(&secState))) {
        sec_device_prepare_unpaired_hello(&secState, pkt.payload.raw, 23);
    }
    pkt.signature = calculateHash(pkt.payload.raw, 185, HOME_ID != 0 ? HOME_ID : 0);

    if (HOME_ID != 0 && gateways.count > 0) {
        for (int i = 0; i < gateways.count; i++) {
            ensurePeer(gateways.macs[i]);
            esp_now_send(gateways.macs[i], reinterpret_cast<uint8_t*>(&pkt), sizeof(pkt));
        }
    } else {
        pairRequested = true;
        pairRequestTime = millis();
        ensurePeer(broadcastAddress);
        esp_now_send(broadcastAddress, reinterpret_cast<uint8_t*>(&pkt), sizeof(pkt));
    }
    lastActivityMs = millis();
    Serial.printf("[EINK] Sent single HELLO (paired=%d, sec_v2=%d)\n", HOME_ID != 0, sec_device_is_v2(&secState));
}

static void sendDisplayRequest(bool forceRefresh, bool fromButton) {
    if (HOME_ID == 0 || gateways.count == 0) return;

    uint16_t battery_mv = 0;
    uint32_t hashToSend = forceRefresh ? 0 : lastRenderedHash;
    uint8_t reqFlags = (forceRefresh ? EINK_REQ_FLAG_FORCE : 0) |
                       (fromButton ? EINK_REQ_FLAG_BUTTON : 0);

    HueMixLinkPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = PKT_EINK_DISPLAY;
    getMyMac(pkt.sourceMAC);
    pkt.payload.raw[0] = EINK_SUBTYPE_REQUEST;
    pkt.payload.raw[1] = battery_mv & 0xFF;
    pkt.payload.raw[2] = (battery_mv >> 8) & 0xFF;
    memcpy(&pkt.payload.raw[3], &hashToSend, sizeof(hashToSend));
    pkt.payload.raw[7] = reqFlags;
    pkt.signature = calculateHash(pkt.payload.raw, 185, HOME_ID);

    uint8_t v2Wire[128];
    const uint8_t* txPtr = reinterpret_cast<const uint8_t*>(&pkt);
    size_t txLen = sizeof(pkt);

    if (sec_device_is_v2(&secState)) {
        const uint8_t backendMac[6] = {0, 0, 0, 0, 0, 0};
        size_t v2Len = sec_device_encode_tx(
            &secState, &secCounter, PKT_EINK_DISPLAY, pkt.sourceMAC, backendMac, 0,
            pkt.payload.raw, 8, v2Wire, sizeof(v2Wire));
        if (v2Len == 0) {
            Serial.println("[EINK] SECURITY_PANIC: halting TX");
            return;
        }
        txPtr = v2Wire;
        txLen = v2Len;
    }

    waitingForPollReply = true;
    pollDoneNoChange = false;
    pollSentTime = millis();
    lastActivityMs = millis();

    bool ok = sendToFirstGateway(txPtr, txLen, true);
    Serial.printf("[EINK] Sent display request (force=%d, hash=0x%08X, ack=%d)\n",
                  forceRefresh, hashToSend, ok);
}

static void sendOtaReadyAnnouncement(uint32_t fwSize) {
    if (HOME_ID == 0 || gateways.count == 0) return;

    HueMixLinkPacket ready;
    memset(&ready, 0, sizeof(ready));
    ready.type = PKT_OTA_READY;
    getMyMac(ready.sourceMAC);
    memset(ready.targetMAC, 0xFF, 6);
    ready.payload.otaReady.firmware_size = fwSize;
    ready.payload.otaReady.battery_mv = 0;
    ready.signature = calculateHash(ready.payload.raw, 185, HOME_ID);

    uint8_t txBuf[sizeof(HueMixLinkPacket)];
    size_t txLen = 0;
    if (sec_device_is_v2(&secState)) {
        Payload_OtaReady r = {fwSize, 0};
        const uint8_t backendMac[6] = {0, 0, 0, 0, 0, 0};
        txLen = sec_device_encode_tx(
            &secState, &secCounter, PKT_OTA_READY, ready.sourceMAC, backendMac, 0,
            reinterpret_cast<const uint8_t*>(&r), sizeof(r), txBuf, sizeof(txBuf));
    } else {
        memcpy(txBuf, &ready, sizeof(ready));
        txLen = sizeof(ready);
    }
    if (txLen > 0) {
        sendToFirstGateway(txBuf, txLen, false);
    }
}

// ── OTA Handlers ─────────────────────────────────────────────────

static void abortOta(const char* reason) {
    Serial.printf("[OTA] ABORT: %s\n", reason);
    if (update_handle) {
        esp_ota_abort(update_handle);
        update_handle = 0;
    }
    otaState = OTA_IDLE;
    otaMode = false;
    expected_chunk_index = 0;
    received_bytes = 0;
}

static void handleOtaNotify(const HueMixLinkPacket* pkt) {
    if (otaState != OTA_IDLE && otaState != OTA_WAITING_NOTIFY) return;
    expected_firmware_size = pkt->payload.otaNotify.firmware_size;
    memcpy(expected_sha256, pkt->payload.otaNotify.sha256_hash, 32);

    update_partition = esp_ota_get_next_update_partition(nullptr);
    if (!update_partition) {
        abortOta("No OTA partition");
        return;
    }

    Serial.printf("[OTA] Starting update: %u bytes\n", expected_firmware_size);
    if (esp_ota_begin(update_partition, OTA_SIZE_UNKNOWN, &update_handle) != ESP_OK) {
        abortOta("esp_ota_begin failed");
        return;
    }

    mbedtls_sha256_init(&sha256_ctx);
    mbedtls_sha256_starts(&sha256_ctx, 0);
    otaState = OTA_RECEIVING;
    otaMode = true;
    expected_chunk_index = 0;
    received_bytes = 0;
    last_ota_activity = millis();
    if (otaWakeTime == 0) otaWakeTime = millis();

    sendOtaReadyAnnouncement(expected_firmware_size);
}

static void handleOtaChunkRaw(uint16_t chunk_idx, const uint8_t* chunk_data, uint16_t data_len) {
    if (otaState != OTA_RECEIVING) return;
    last_ota_activity = millis();
    if (chunk_idx != expected_chunk_index) return;

    if (esp_ota_write(update_handle, chunk_data, data_len) != ESP_OK) {
        abortOta("esp_ota_write failed");
        return;
    }
    mbedtls_sha256_update(&sha256_ctx, chunk_data, data_len);
    received_bytes += data_len;
    expected_chunk_index++;

    if (chunk_idx % 50 == 0) {
        Serial.printf("[OTA] Progress: %u / %u bytes (%.1f%%)\n",
                      received_bytes, expected_firmware_size,
                      expected_firmware_size ? (received_bytes * 100.0f) / expected_firmware_size : 0.0f);
    }
}

static void handleOtaCheckpointReq() {
    if (otaState != OTA_RECEIVING) return;
    uint16_t last_chunk = (expected_chunk_index > 0) ? (expected_chunk_index - 1) : 0;

    HueMixLinkPacket ack;
    memset(&ack, 0, sizeof(ack));
    ack.type = PKT_OTA_CHUNK_ACK;
    getMyMac(ack.sourceMAC);
    ack.payload.otaChunkAck.last_chunk_index = last_chunk;
    ack.signature = calculateHash(ack.payload.raw, 185, HOME_ID);

    uint8_t txBuf[sizeof(HueMixLinkPacket)];
    size_t txLen = 0;
    if (sec_device_is_v2(&secState)) {
        Payload_OtaChunkAck a = {last_chunk};
        const uint8_t backendMac[6] = {0, 0, 0, 0, 0, 0};
        txLen = sec_device_encode_tx(
            &secState, &secCounter, PKT_OTA_CHUNK_ACK, ack.sourceMAC, backendMac, 0,
            reinterpret_cast<const uint8_t*>(&a), sizeof(a), txBuf, sizeof(txBuf));
    } else {
        memcpy(txBuf, &ack, sizeof(ack));
        txLen = sizeof(ack);
    }
    if (txLen > 0) sendToFirstGateway(txBuf, txLen, false);
}

static void handleOtaComplete() {
    if (otaState != OTA_RECEIVING) return;
    otaState = OTA_VALIDATING;

    uint8_t calc_sha256[32];
    mbedtls_sha256_finish(&sha256_ctx, calc_sha256);
    mbedtls_sha256_free(&sha256_ctx);

    if (memcmp(calc_sha256, expected_sha256, 32) != 0) {
        abortOta("SHA256 mismatch");
        return;
    }
    if (esp_ota_end(update_handle) != ESP_OK) {
        abortOta("esp_ota_end failed");
        return;
    }
    update_handle = 0;
    if (esp_ota_set_boot_partition(update_partition) != ESP_OK) {
        abortOta("esp_ota_set_boot_partition failed");
        return;
    }

    Serial.println("[OTA] Update successful! Rebooting...");
    otaState = OTA_COMPLETE;
    delay(200);
    ESP.restart();
}

// ── Plugin Payload Parsing ───────────────────────────────────────

static void handleEinkPayload(const uint8_t* pt, size_t pt_len) {
    if (pt_len < 1) return;
    uint8_t subtype = pt[0];

    if (subtype == EINK_SUBTYPE_DASHBOARD && pt_len >= (sizeof(EinkDashboardPayload) - sizeof(uint32_t))) {
        memset(&currentDash, 0, sizeof(currentDash));
        size_t copyLen = (pt_len >= sizeof(EinkDashboardPayload)) ? sizeof(EinkDashboardPayload) : (sizeof(EinkDashboardPayload) - sizeof(uint32_t));
        memcpy(&currentDash, pt, copyLen);
        // Guarantee NUL termination on all string fields
        currentDash.date_str[sizeof(currentDash.date_str) - 1] = '\0';
        currentDash.updated_str[sizeof(currentDash.updated_str) - 1] = '\0';
        currentDash.sunset_str[sizeof(currentDash.sunset_str) - 1] = '\0';
        currentDash.door_alert_name[sizeof(currentDash.door_alert_name) - 1] = '\0';
        currentDash.core_ver_str[sizeof(currentDash.core_ver_str) - 1] = '\0';
        currentDash.plugin_upd_str[sizeof(currentDash.plugin_upd_str) - 1] = '\0';
        currentDash.device_ota_str[sizeof(currentDash.device_ota_str) - 1] = '\0';
        currentDash.next_healthy_str[sizeof(currentDash.next_healthy_str) - 1] = '\0';
        for (int i = 0; i < MAX_BAT_ITEMS; i++) {
            currentDash.bat_items[i].name[sizeof(currentDash.bat_items[i].name) - 1] = '\0';
        }

        if (currentDash.server_local_epoch >= 1700000000UL) {
            syncClockFromServer(currentDash.server_local_epoch);
        }
        if (currentDash.refresh_interval_min >= 5 && currentDash.refresh_interval_min <= 1440) {
            refreshIntervalMin = currentDash.refresh_interval_min;
        }
        waitingForPollReply = false;
        bool force = (currentDash.flags & EINK_DASH_FORCE_RENDER) != 0;
        if (force || currentDash.content_hash != lastRenderedHash || lastRenderedHash == 0) {
            pendingRenderDashboard = true;
            Serial.printf("[EINK] Queued dashboard render (hash=0x%08X, force=%d)\n",
                          currentDash.content_hash, force);
        } else {
            pollDoneNoChange = true;
            Serial.println("[EINK] Dashboard hash unchanged, skipping refresh");
        }
    } else if (subtype == EINK_SUBTYPE_NO_CHANGE && pt_len >= (sizeof(EinkNoChangePayload) - sizeof(uint32_t))) {
        EinkNoChangePayload nc;
        memset(&nc, 0, sizeof(nc));
        size_t copyLen = (pt_len >= sizeof(EinkNoChangePayload)) ? sizeof(EinkNoChangePayload) : (sizeof(EinkNoChangePayload) - sizeof(uint32_t));
        memcpy(&nc, pt, copyLen);
        if (nc.server_local_epoch >= 1700000000UL) {
            syncClockFromServer(nc.server_local_epoch);
        }
        if (nc.refresh_interval_min >= 5 && nc.refresh_interval_min <= 1440) {
            refreshIntervalMin = nc.refresh_interval_min;
        }
        waitingForPollReply = false;
        pollDoneNoChange = true;
        Serial.printf("[EINK] Server replied NO_CHANGE (next wake interval %u min)\n", refreshIntervalMin);
    } else if (subtype == EINK_SUBTYPE_MESSAGE && pt_len >= 36) {
        currentMsg.accentRed = (pt[1] & 0x01) != 0;
        uint8_t tlen = pt[2];
        if (tlen > MAX_TITLE_LEN) tlen = MAX_TITLE_LEN;
        memcpy(currentMsg.title, &pt[3], tlen);
        currentMsg.title[tlen] = '\0';

        uint8_t blen = pt[35];
        if (blen > MAX_BODY_LEN) blen = MAX_BODY_LEN;
        if (36 + blen > pt_len) blen = (pt_len > 36) ? (pt_len - 36) : 0;
        memcpy(currentMsg.body, &pt[36], blen);
        currentMsg.body[blen] = '\0';

        currentMsg.valid = true;
        waitingForPollReply = false;
        pendingRenderMessage = true;
        Serial.printf("[EINK] Queued fallback message: title='%s' red=%d\n", currentMsg.title, currentMsg.accentRed);
    } else if (subtype == EINK_SUBTYPE_CLEAR) {
        waitingForPollReply = false;
        pendingClearScreen = true;
        Serial.println("[EINK] Queued screen clear");
    }
}

// ── ESP-NOW RX ───────────────────────────────────────────────────

static void processV1Packet(HueMixLinkPacket* rx, const uint8_t* mac) {
    if (rx->type == PKT_OTA_NOTIFY || rx->type == PKT_OTA_CHUNK ||
        rx->type == PKT_OTA_CHECKPOINT_REQ || rx->type == PKT_OTA_COMPLETE ||
        rx->type == PKT_OTA_ABORT) {
        if (HOME_ID != 0 && rx->signature != calculateHash(rx->payload.raw, 185, HOME_ID)) return;
    }

    if (rx->type == PKT_OTA_NOTIFY)         { handleOtaNotify(rx); return; }
    if (rx->type == PKT_OTA_CHUNK)          { handleOtaChunkRaw(rx->payload.otaChunk.chunk_index, rx->payload.otaChunk.data, rx->payload.otaChunk.data_len); return; }
    if (rx->type == PKT_OTA_CHECKPOINT_REQ) { handleOtaCheckpointReq(); return; }
    if (rx->type == PKT_OTA_COMPLETE)       { handleOtaComplete(); return; }
    if (rx->type == PKT_OTA_ABORT)          { abortOta("Server abort"); return; }

    if (rx->type == PKT_PAIR_CONFIRM) {
        if (HOME_ID == 0 && pairRequested && (millis() - pairRequestTime) <= PAIR_WINDOW_MS && sec_pairing_allow_v1_confirm(&secState)) {
            if (rx->signature == calculateHash(rx->payload.raw, 185, 0)) {
                HOME_ID = rx->payload.pair.newHomeID;
                pairRequested = false;
                addGateway(mac);
                prefs.putUInt("hid", HOME_ID);
                Serial.printf("[EINK] PAIRED (v1)! HOME_ID=0x%X\n", HOME_ID);
                pendingPairPoll = true;
            }
        }
        return;
    }

    if (rx->type == PKT_SYS_CMD) {
        if (HOME_ID != 0 && rx->signature == calculateHash(rx->payload.raw, 185, HOME_ID)) {
            if (rx->payload.sys.cmd == CMD_UPGRADE_TO_V2 && !sec_device_is_v2(&secState)) {
                pendingUpgradeHello = true;
            }
        }
        return;
    }

    if (rx->type == PKT_ACK_TO_BTN) {
        ackReceived = true;
        if (rx->payload.gwList.count > 0 && HOME_ID != 0 && rx->signature == calculateHash(rx->payload.raw, 185, HOME_ID)) {
            mergeGatewayList(rx->payload.gwList);
        }
        return;
    }

    if (rx->type == PKT_EINK_DISPLAY) {
        if (HOME_ID != 0 && rx->signature != calculateHash(rx->payload.raw, 185, HOME_ID)) return;
        handleEinkPayload(rx->payload.raw, 185);
    }
}

static void onDataRecv(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    const uint8_t* mac = info->src_addr;

    if (len != static_cast<int>(sizeof(HueMixLinkPacket))) {
        if (len < V2_MIN_FRAME_SIZE || len > V2_MAX_FRAME_ESP32 || data[1] != PROTO_VERSION_V2) return;

        uint8_t myMac[6];
        getMyMac(myMac);
        HueMixLinkHeaderV2 hdr;
        static uint8_t pt[1440];
        size_t pt_len = 0;
        uint32_t newHomeId = 0;
        uint8_t ackBuf[96];
        size_t ackLen = 0;

        bool wasV1 = !sec_device_is_v2(&secState);
        SecRxResult res = sec_device_handle_rx_v2(
            &secState, &secCounter, myMac, data, static_cast<size_t>(len),
            &hdr, pt, sizeof(pt), &pt_len, &newHomeId, ackBuf, sizeof(ackBuf), &ackLen);

        if (res == SEC_RX_PAIRED_V2 && (HOME_ID == 0 || wasV1) && pairRequested && (millis() - pairRequestTime) <= PAIR_WINDOW_MS) {
            HOME_ID = newHomeId;
            pairRequested = false;
            addGateway(mac);
            ackReceived = true;
            prefs.putUInt("hid", HOME_ID);
            ensurePeer(mac);
            esp_now_send(mac, ackBuf, ackLen);
            pendingPairPoll = true;
            Serial.printf("[EINK] PAIRED (v2)! HOME_ID=0x%X\n", HOME_ID);
        } else if (res == SEC_RX_DATA_V2 && hdr.type == PKT_SYS_CMD) {
            uint8_t rspBuf[96];
            size_t rspLen = 0;
            if (sec_device_handle_set_pin_cmd(&secState, &secCounter, myMac, pt, pt_len, rspBuf, sizeof(rspBuf), &rspLen)) {
                ensurePeer(mac);
                esp_now_send(mac, rspBuf, rspLen);
            }
        } else if (res == SEC_RX_DATA_V2 && (hdr.type == PKT_OTA_NOTIFY || hdr.type == PKT_OTA_CHUNK ||
                   hdr.type == PKT_OTA_CHECKPOINT_REQ || hdr.type == PKT_OTA_COMPLETE || hdr.type == PKT_OTA_ABORT)) {
            if (hdr.type == PKT_OTA_CHUNK && pt_len >= sizeof(Payload_OtaChunkV2Header)) {
                Payload_OtaChunkV2Header ch;
                memcpy(&ch, pt, sizeof(ch));
                if (sizeof(ch) + ch.data_len <= pt_len) {
                    handleOtaChunkRaw(ch.chunk_index, pt + sizeof(ch), ch.data_len);
                }
            } else {
                HueMixLinkPacket synth;
                memset(&synth, 0, sizeof(synth));
                synth.type = hdr.type;
                memcpy(synth.sourceMAC, hdr.sourceMAC, 6);
                memcpy(synth.targetMAC, myMac, 6);
                size_t cp = (pt_len > sizeof(synth.payload.raw)) ? sizeof(synth.payload.raw) : pt_len;
                memcpy(synth.payload.raw, pt, cp);
                if (hdr.type == PKT_OTA_NOTIFY) handleOtaNotify(&synth);
                else if (hdr.type == PKT_OTA_CHECKPOINT_REQ) handleOtaCheckpointReq();
                else if (hdr.type == PKT_OTA_COMPLETE) handleOtaComplete();
                else if (hdr.type == PKT_OTA_ABORT) abortOta("Server abort");
            }
        } else if (res == SEC_RX_DATA_V2 && hdr.type == PKT_ACK_TO_BTN) {
            ackReceived = true;
            if (pt_len >= sizeof(Payload_GatewayList)) {
                Payload_GatewayList rxList;
                memcpy(&rxList, pt, sizeof(rxList));
                mergeGatewayList(rxList);
            }
        } else if (res == SEC_RX_DATA_V2 && hdr.type == PKT_GW_LIST_UPD && pt_len >= sizeof(Payload_GatewayList)) {
            memcpy(&gateways, pt, sizeof(gateways));
            saveGateways();
        } else if (res == SEC_RX_DATA_V2 && hdr.type == PKT_EINK_DISPLAY) {
            handleEinkPayload(pt, pt_len);
        }
        return;
    }

    processV1Packet(reinterpret_cast<HueMixLinkPacket*>(const_cast<uint8_t*>(data)), mac);
}

// ── Factory Reset & Serial Console ───────────────────────────────

static void factoryReset() {
    Serial.println("[EINK] Factory reset: clearing HOME_ID, gateways, hash, and Security v2 state...");
    sec_device_on_factory_reset(&secState);
    prefs.clear();
    HOME_ID = 0;
    lastRenderedHash = 0;
    rtc_timeSynced = false;
    rtc_lastSyncEpoch = 0;
    rtc_driftScale = 1.0f;
    rtc_driftCalibrated = false;
    memset(&gateways, 0, sizeof(gateways));
    delay(200);
    ESP.restart();
}

static void printHelp() {
    Serial.println();
    Serial.println("Serial Commands (115200 baud):");
    Serial.println("  p - Send single HELLO / pair request");
    Serial.println("  q - Force poll dashboard from server");
    Serial.println("  o - Enter 30s OTA mode");
    Serial.println("  c - Clear e-Ink display to white");
    Serial.println("  r - Factory reset (unpair & reboot)");
    Serial.println("  s - Enter deep sleep now");
    Serial.println("  h - Show this help");
    Serial.println();
}

static void enterOtaMode() {
    if (otaMode) return;
    Serial.println("[OTA] Entering OTA mode (staying awake 30s for NOTIFY)...");
    pendingSinglePress = false;
    otaState = OTA_WAITING_NOTIFY;
    otaMode = true;
    otaWakeTime = millis();
    lastActivityMs = millis();
    sendOtaReadyAnnouncement(0);
}

// ── Setup & Loop ─────────────────────────────────────────────────

void setup() {
    Serial.begin(115200);
    delay(100);
    Serial.printf("\n=== HueMix-Link e-Ink Display v%s ===\n", FIRMWARE_VERSION);

    rtc_gpio_deinit(static_cast<gpio_num_t>(PIN_RESET));
    pinMode(PIN_RESET, INPUT_PULLDOWN);
    Serial.printf("[BTN] GPIO %d initial level: %d\n", PIN_RESET, digitalRead(PIN_RESET));

    prefs.begin("hml-eink", false);
    HOME_ID = prefs.getUInt("hid", 0);
    lastRenderedHash = prefs.getUInt("hash", 0);
    refreshIntervalMin = prefs.getUShort("rmin", DEFAULT_REFRESH_MIN);
    if (refreshIntervalMin < 5 || refreshIntervalMin > 1440) refreshIntervalMin = DEFAULT_REFRESH_MIN;
    memset(&gateways, 0, sizeof(gateways));
    prefs.getBytes("gw", &gateways, sizeof(gateways));
    if (gateways.count > MAX_GATEWAYS) gateways.count = 0;

    sec_device_init(&secState, &secCounter);

    WiFi.mode(WIFI_STA);
    WiFi.disconnect();
    esp_wifi_set_channel(HUEMIXLINK_CHANNEL, WIFI_SECOND_CHAN_NONE);

    if (esp_now_init() != ESP_OK) {
        Serial.println("[EINK] ESP-NOW init failed!");
    } else {
        esp_now_register_recv_cb(onDataRecv);
    }

    Serial.printf("[EINK] MAC: %s | HOME_ID: 0x%X | Gateways: %u | SecV2: %d | Hash: 0x%08X\n",
                  getMacString().c_str(), HOME_ID, gateways.count, sec_device_is_v2(&secState), lastRenderedHash);

    esp_sleep_wakeup_cause_t wakeCause = esp_sleep_get_wakeup_cause();
    lastActivityMs = millis();

    if (wakeCause == ESP_SLEEP_WAKEUP_EXT1) {
        wakeupFromReset = true;
        Serial.println("[WAKE] Button (GPIO 14 EXT1)");
    } else if (wakeCause == ESP_SLEEP_WAKEUP_TIMER) {
        Serial.println("[WAKE] Hourly timer");
        if (HOME_ID != 0) {
            sendDisplayRequest(false, false);
        } else {
            goToDeepSleep();
        }
    } else {
        // Cold boot or software reboot (e.g. post-OTA or post-factory-reset)
        esp_reset_reason_t rr = esp_reset_reason();
        Serial.printf("[WAKE] Cold/SW boot (reason=%d)\n", static_cast<int>(rr));

        if (HOME_ID == 0) {
            // First boot / unpaired: draw unpaired UI once, do NOT broadcast HELLO automatically
            renderStatusScreen(
                "HueMix-Link e-Ink",
                "Ready to pair.\n\nPress button once to pair with HueMix-Link.",
                true);
            goToDeepSleep();
        } else {
            // Already paired: keep existing e-Ink image! Report HELLO if post-OTA, then poll.
            if (rr == ESP_RST_SW) {
                sendHello();
                delay(150);
            }
            sendDisplayRequest(false, false);
        }
    }

    printHelp();
}

void loop() {
    unsigned long now = millis();

    // 1. Security v2 upgrade request
    if (pendingUpgradeHello) {
        pendingUpgradeHello = false;
        pairRequested = true;
        pairRequestTime = now;
        sendHello();
    }

    // 2. Wake-from-reset button latch (if user already released button before loop started)
    if (wakeupFromReset) {
        wakeupFromReset = false;
        if (digitalRead(PIN_RESET) == LOW && !otaMode) {
            resetTapCount = 1;
            lastResetPressMs = now;
            pendingSinglePress = true;
            pendingSinglePressMs = now;
            lastActivityMs = now;
            Serial.println("[BTN] Wake tap latched, waiting for possible second tap...");
        }
    }

    // 3. Button edge detection (active-HIGH, matching door_sensor.cpp / motion_sensor.cpp)
    static bool btnWasHigh = false;
    static unsigned long btnPressStart = 0;

    bool btnHigh = (digitalRead(PIN_RESET) == HIGH);
    if (btnHigh && !btnWasHigh) {
        btnPressStart = now;
        if (now - lastResetPressMs < DOUBLE_TAP_WINDOW_MS) {
            resetTapCount++;
            if (resetTapCount > 2) resetTapCount = 2;
            if (resetTapCount >= 2 && pendingSinglePress) {
                pendingSinglePress = false;
            }
        } else {
            resetTapCount = 1;
        }
        lastResetPressMs = now;
        lastActivityMs = now;
    }

    if (!btnHigh && btnWasHigh) {
        unsigned long pressDur = now - btnPressStart;
        if (resetTapCount >= 2 && !otaMode) {
            resetTapCount = 0;
            enterOtaMode();
        } else if (resetTapCount == 1 && pressDur < FACTORY_RESET_HOLD_MS && !pendingSinglePress) {
            pendingSinglePress = true;
            pendingSinglePressMs = now;
            lastActivityMs = now;
        }
    }
    btnWasHigh = btnHigh;

    // 4. Confirm single tap after 500ms window
    if (pendingSinglePress && (now - pendingSinglePressMs) >= SINGLE_PRESS_DELAY_MS) {
        pendingSinglePress = false;
        resetTapCount = 0;
        if (HOME_ID == 0) {
            Serial.println("[BTN] Single press (unpaired) -> sending single HELLO");
            sendHello();
        } else {
            Serial.println("[BTN] Single press (paired) -> forcing dashboard refresh");
            sendDisplayRequest(true, true);
        }
    }

    // 5. 5-second hold -> Factory reset (only when paired, or after explicit hold; prevents loop if pin stuck HIGH)
    if (digitalRead(PIN_RESET) == HIGH && !otaMode && HOME_ID != 0) {
        unsigned long holdStart = millis();
        while (digitalRead(PIN_RESET) == HIGH) {
            if (millis() - holdStart >= FACTORY_RESET_HOLD_MS) {
                factoryReset();
            }
            delay(10);
        }
        lastActivityMs = millis();
    }

    // 6. OTA timeout watchdogs (use fresh millis() to avoid unsigned underflow)
    unsigned long tNow = millis();
    if (otaMode) {
        if (otaState == OTA_WAITING_NOTIFY && (tNow - otaWakeTime) > OTA_NOTIFY_WAIT_MS) {
            abortOta("No NOTIFY within 30s");
            goToDeepSleep();
        } else if (otaState == OTA_RECEIVING) {
            if ((tNow - last_ota_activity) > OTA_CHUNK_TIMEOUT_MS) {
                abortOta("Chunk timeout");
                goToDeepSleep();
            }
            if ((tNow - otaWakeTime) > OTA_OVERALL_TIMEOUT_MS) {
                abortOta("Overall OTA timeout");
                goToDeepSleep();
            }
        }
    }

    // 7. Pairing completed -> skip intermediate splash, go straight to main dashboard!
    if (pendingPairPoll) {
        pendingPairPoll = false;
        lastRenderedHash = 0;
        prefs.putUInt("hash", 0);
        sendHello(); // Announce paired state so plugin registers device immediately
        delay(120);
        sendDisplayRequest(true, false);
    }

    // 8. Deferred e-Ink rendering (never inside ESP-NOW RX callback, never during OTA)
    if (!otaMode) {
        if (pendingRenderDashboard) {
            pendingRenderDashboard = false;
            renderDashboard(currentDash);
            lastRenderedHash = currentDash.content_hash;
            prefs.putUInt("hash", lastRenderedHash);
            prefs.putUShort("rmin", refreshIntervalMin);
            goToDeepSleep();
        }
        if (pendingRenderMessage && currentMsg.valid) {
            pendingRenderMessage = false;
            renderStatusScreen(currentMsg.title, currentMsg.body, currentMsg.accentRed);
            goToDeepSleep();
        }
        if (pendingClearScreen) {
            pendingClearScreen = false;
            lastRenderedHash = 0;
            prefs.putUInt("hash", 0);
            renderClearScreen();
            goToDeepSleep();
        }
    }

    // 9. Poll timeout / NO_CHANGE -> sleep cleanly
    tNow = millis();
    if (pollDoneNoChange && !otaMode && !pendingSinglePress) {
        prefs.putUShort("rmin", refreshIntervalMin);
        goToDeepSleep();
    }
    if (waitingForPollReply && (tNow - pollSentTime) >= POLL_RESPONSE_WAIT_MS) {
        Serial.println("[EINK] Poll response timeout, returning to sleep");
        waitingForPollReply = false;
        goToDeepSleep();
    }

    // 10. Pairing window expiry (unpaired single press waits 30s for pair confirm)
    if (pairRequested && (tNow - pairRequestTime) > PAIR_WINDOW_MS) {
        Serial.println("[EINK] Pairing window ended, returning to sleep");
        pairRequested = false;
        goToDeepSleep();
    }

    // 11. Idle auto-sleep (when not waiting for OTA, pairing, poll, or double-tap)
    if (!otaMode && !pairRequested && !waitingForPollReply && !pendingSinglePress &&
        (tNow - lastActivityMs) > IDLE_SLEEP_DELAY_MS) {
        goToDeepSleep();
    }

    // 12. Serial console commands (useful during awake windows / USB debugging)
    if (Serial.available()) {
        char cmd = static_cast<char>(Serial.read());
        lastActivityMs = now;
        switch (cmd) {
            case 'p': case 'P': sendHello(); break;
            case 'q': case 'Q': sendDisplayRequest(true, true); break;
            case 'o': case 'O': enterOtaMode(); break;
            case 'c': case 'C': renderClearScreen(); break;
            case 'r': case 'R': factoryReset(); break;
            case 's': case 'S': goToDeepSleep(); break;
            case 'h': case 'H': printHelp(); break;
            default: break;
        }
    }

    delay(10);
}
