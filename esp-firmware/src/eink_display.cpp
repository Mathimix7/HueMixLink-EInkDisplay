/*
  HUEMIXLINK V3 - E-INK DISPLAY
  ESP32-WROOM-32D + Waveshare 7.5" (B) V2 800x480 3-Color e-Paper
  Plugin device: ESP-NOW (Security v2 + v1 fallback), Pairing, OTA, e-Ink rendering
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
#include <mbedtls/sha256.h>

#include <Fonts/FreeMonoBold9pt7b.h>
#include <Fonts/FreeMonoBold12pt7b.h>
#include <Fonts/FreeMonoBold18pt7b.h>
#include <Fonts/FreeMonoBold24pt7b.h>

// --- Plugin Constants ---
#define DEV_PLUGIN_MARKER         0xFE
#define EINK_DISPLAY_DEVICE_TYPE  0
#define PKT_EINK_DISPLAY          0x5A

// d0bd5e60-4722-4c47-a7ff-000244a8be4d
static const uint8_t PLUGIN_UUID[16] = {
    0xd0, 0xbd, 0x5e, 0x60, 0x47, 0x22, 0x4c, 0x47,
    0xa7, 0xff, 0x00, 0x02, 0x44, 0xa8, 0xbe, 0x4d
};

#define EINK_SUBTYPE_MESSAGE  0x01
#define EINK_SUBTYPE_CLEAR    0x02
#define EINK_SUBTYPE_REQUEST  0x03

#define MAX_TITLE_LEN         32
#define MAX_BODY_LEN          140

// --- Timing ---
#define HELLO_INTERVAL_MS     5000UL
#define POLL_INTERVAL_MS      60000UL
#define ACK_TIMEOUT_MS        75UL
#define OTA_TIMEOUT_MS        30000UL

#ifndef FIRMWARE_VERSION
#define FIRMWARE_VERSION "1.0.0"
#endif

// --- Display & Storage ---
Epd7in5bc display(
    EPD_CS_PIN,
    EPD_DC_PIN,
    EPD_RST_PIN,
    EPD_BUSY_PIN,
    EPD_PWR_PIN,
    EPD_SCK_PIN,
    EPD_MOSI_PIN);

Preferences prefs;
uint32_t HOME_ID = 0;
Payload_GatewayList gateways;
SecPairingState secState;
SecCounter secCounter;
uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

bool pairRequested = false;
unsigned long pairRequestTime = 0;
volatile bool pendingUpgradeHello = false;
volatile bool ackReceived = false;
volatile bool pendingRenderMessage = false;
volatile bool pendingClearScreen = false;
volatile bool pendingPairRender = false;

unsigned long lastHelloMs = 0;
unsigned long lastPollMs = 0;

// --- Message State ---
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
const esp_partition_t* update_partition = nullptr;
esp_ota_handle_t update_handle = 0;
mbedtls_sha256_context sha256_ctx;
uint32_t expected_firmware_size = 0;
uint32_t received_bytes = 0;
uint16_t expected_chunk_index = 0;
uint8_t expected_sha256[32];
unsigned long last_ota_activity = 0;

// ── Helpers ──────────────────────────────────────────────────────

static String getMacString() {
    uint8_t mac[6];
    WiFi.macAddress(mac);
    char buf[18];
    snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return String(buf);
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

// ── e-Ink Rendering ──────────────────────────────────────────────

static void drawWrappedText(int16_t x, int16_t y, int16_t maxWidth, int16_t lineHeight, const char* text) {
    String remaining(text);
    int16_t curY = y;
    while (remaining.length() > 0 && curY < display.height() - 60) {
        int splitIdx = remaining.length();
        int nlIdx = remaining.indexOf('\n');
        if (nlIdx >= 0) {
            splitIdx = nlIdx;
        }

        // Measure and wrap by word
        String line = remaining.substring(0, splitIdx);
        int16_t x1, y1;
        uint16_t w, h;
        display.getTextBounds(line, x, curY, &x1, &y1, &w, &h);
        while (w > static_cast<uint16_t>(maxWidth) && line.length() > 1) {
            int lastSpace = line.lastIndexOf(' ');
            if (lastSpace > 0) {
                line = line.substring(0, lastSpace);
            } else {
                line = line.substring(0, line.length() - 1);
            }
            display.getTextBounds(line, x, curY, &x1, &y1, &w, &h);
        }

        display.setCursor(x, curY);
        display.print(line);
        curY += lineHeight;

        size_t consumed = line.length();
        remaining = remaining.substring(consumed);
        remaining.trim();
    }
}

static void renderStatusScreen(const char* headline, const char* body, bool accentRed) {
    const int16_t w = display.width();
    const int16_t h = display.height();

    display.initPanel();
    display.setRotation(0);
    display.fillScreen(EPD_WHITE);

    // Outer frame
    display.drawRect(8, 8, w - 16, h - 16, EPD_BLACK);
    display.drawRect(14, 14, w - 28, h - 28, accentRed ? EPD_RED : EPD_BLACK);

    // Header bar
    display.fillRect(24, 24, w - 48, 84, accentRed ? EPD_RED : EPD_BLACK);
    display.setFont(&FreeMonoBold24pt7b);
    display.setTextColor(EPD_WHITE);
    display.setCursor(44, 80);
    display.print(headline);

    // Body text
    display.setFont(&FreeMonoBold18pt7b);
    display.setTextColor(EPD_BLACK);
    drawWrappedText(44, 170, w - 88, 42, body);

    // Footer divider & device info
    display.drawFastHLine(24, h - 68, w - 48, EPD_BLACK);
    display.setFont(&FreeMonoBold9pt7b);
    display.setTextColor(EPD_BLACK);
    display.setCursor(44, h - 38);
    display.printf("MAC: %s  |  v%s  |  %s",
                   getMacString().c_str(),
                   FIRMWARE_VERSION,
                   HOME_ID != 0 ? (sec_device_is_v2(&secState) ? "Paired (v2)" : "Paired (v1)") : "Unpaired");

    display.display();
    display.sleep();
}

static void renderClearScreen() {
    display.initPanel();
    display.clear();
    display.sleep();
}

// ── HueMix-Link TX ───────────────────────────────────────────────

static void sendHello() {
    HueMixLinkPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = PKT_HELLO;
    WiFi.macAddress(pkt.sourceMAC);

    pkt.payload.raw[0] = DEV_PLUGIN_MARKER;
    pkt.payload.raw[1] = 0;
    memcpy(&pkt.payload.raw[2], PLUGIN_UUID, 16);
    pkt.payload.raw[18] = EINK_DISPLAY_DEVICE_TYPE;

    uint8_t major = 1, minor = 0, patch = 0;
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
    Serial.printf("[EINK] Sent HELLO (paired=%d, sec_v2=%d)\n", HOME_ID != 0, sec_device_is_v2(&secState));
}

static void sendDisplayRequest() {
    if (HOME_ID == 0 || gateways.count == 0) return;

    uint16_t battery_mv = 0; // Wire an ADC divider later if running on battery
    HueMixLinkPacket pkt;
    memset(&pkt, 0, sizeof(pkt));
    pkt.type = PKT_EINK_DISPLAY;
    WiFi.macAddress(pkt.sourceMAC);
    pkt.payload.raw[0] = EINK_SUBTYPE_REQUEST;
    pkt.payload.raw[1] = battery_mv & 0xFF;
    pkt.payload.raw[2] = (battery_mv >> 8) & 0xFF;
    pkt.signature = calculateHash(pkt.payload.raw, 185, HOME_ID);

    uint8_t v2Wire[128];
    const uint8_t* txPtr = reinterpret_cast<const uint8_t*>(&pkt);
    size_t txLen = sizeof(pkt);

    if (sec_device_is_v2(&secState)) {
        const uint8_t backendMac[6] = {0, 0, 0, 0, 0, 0};
        size_t v2Len = sec_device_encode_tx(
            &secState, &secCounter, PKT_EINK_DISPLAY, pkt.sourceMAC, backendMac, 0,
            pkt.payload.raw, 3, v2Wire, sizeof(v2Wire));
        if (v2Len == 0) {
            Serial.println("[EINK] SECURITY_PANIC: halting TX");
            return;
        }
        txPtr = v2Wire;
        txLen = v2Len;
    }

    sendToFirstGateway(txPtr, txLen, true);
}

// ── OTA Handlers ─────────────────────────────────────────────────

static void abortOta(const char* reason) {
    Serial.printf("[OTA] ABORT: %s\n", reason);
    if (update_handle) {
        esp_ota_abort(update_handle);
        update_handle = 0;
    }
    otaState = OTA_IDLE;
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
    expected_chunk_index = 0;
    received_bytes = 0;
    last_ota_activity = millis();

    HueMixLinkPacket ready;
    memset(&ready, 0, sizeof(ready));
    ready.type = PKT_OTA_READY;
    WiFi.macAddress(ready.sourceMAC);
    memset(ready.targetMAC, 0xFF, 6);
    ready.payload.otaReady.firmware_size = expected_firmware_size;
    ready.payload.otaReady.battery_mv = 0;
    ready.signature = calculateHash(ready.payload.raw, 185, HOME_ID);

    uint8_t txBuf[sizeof(HueMixLinkPacket)];
    size_t txLen = 0;
    if (sec_device_is_v2(&secState)) {
        Payload_OtaReady r = {expected_firmware_size, 0};
        const uint8_t backendMac[6] = {0, 0, 0, 0, 0, 0};
        txLen = sec_device_encode_tx(
            &secState, &secCounter, PKT_OTA_READY, ready.sourceMAC, backendMac, 0,
            reinterpret_cast<const uint8_t*>(&r), sizeof(r), txBuf, sizeof(txBuf));
    } else {
        memcpy(txBuf, &ready, sizeof(ready));
        txLen = sizeof(ready);
    }
    if (txLen > 0) sendToFirstGateway(txBuf, txLen, false);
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
    WiFi.macAddress(ack.sourceMAC);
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

    if (subtype == EINK_SUBTYPE_MESSAGE && pt_len >= 36) {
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
        pendingRenderMessage = true;
        Serial.printf("[EINK] Queued message: title='%s' red=%d\n", currentMsg.title, currentMsg.accentRed);
    } else if (subtype == EINK_SUBTYPE_CLEAR) {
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
                sendHello();
                pendingPairRender = true;
                lastPollMs = 0;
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
        WiFi.macAddress(myMac);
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
            pendingPairRender = true;
            lastPollMs = 0;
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
    Serial.println("[EINK] Factory reset: clearing HOME_ID, gateways, and Security v2 state...");
    sec_device_on_factory_reset(&secState);
    prefs.clear();
    HOME_ID = 0;
    memset(&gateways, 0, sizeof(gateways));
    delay(200);
    ESP.restart();
}

static void printHelp() {
    Serial.println();
    Serial.println("Serial Commands (115200 baud):");
    Serial.println("  p - Send HELLO / request pairing");
    Serial.println("  q - Poll HueMix-Link server for latest display message");
    Serial.println("  t - Draw local status screen");
    Serial.println("  c - Clear e-Ink display to white");
    Serial.println("  r - Factory reset (unpair & reboot)");
    Serial.println("  h - Show this help");
    Serial.println();
}

// ── Setup & Loop ─────────────────────────────────────────────────

void setup() {
    Serial.begin(115200);
    delay(400);
    Serial.printf("\n=== HueMix-Link e-Ink Display v%s ===\n", FIRMWARE_VERSION);

    prefs.begin("hml-eink", false);
    HOME_ID = prefs.getUInt("hid", 0);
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

    Serial.printf("[EINK] MAC: %s | HOME_ID: 0x%X | Gateways: %u | SecV2: %d\n",
                  getMacString().c_str(), HOME_ID, gateways.count, sec_device_is_v2(&secState));

    if (display.begin()) {
        if (HOME_ID == 0) {
            renderStatusScreen(
                "HueMix-Link e-Ink",
                "Ready to pair.\nOpen HueMix-Link Pairing UI to add this display.",
                true);
        } else {
            renderStatusScreen(
                "HueMix-Link e-Ink",
                "Paired and online.\nWaiting for content from HueMix-Link...",
                false);
        }
    }

    sendHello();
    lastHelloMs = millis();
    if (HOME_ID != 0) {
        sendDisplayRequest();
        lastPollMs = millis();
    }

    printHelp();
}

void loop() {
    unsigned long now = millis();

    // OTA timeout watchdog
    if (otaState == OTA_RECEIVING && (now - last_ota_activity) > OTA_TIMEOUT_MS) {
        abortOta("Transfer timeout");
    }

    // Security v2 upgrade request
    if (pendingUpgradeHello) {
        pendingUpgradeHello = false;
        pairRequested = true;
        pairRequestTime = now;
        sendHello();
    }

    // Unpaired HELLO beacons
    if (HOME_ID == 0 && (now - lastHelloMs) >= HELLO_INTERVAL_MS) {
        lastHelloMs = now;
        sendHello();
    }

    // Periodic poll when paired (skip while OTA is active)
    if (HOME_ID != 0 && otaState == OTA_IDLE && (now - lastPollMs) >= POLL_INTERVAL_MS) {
        lastPollMs = now;
        sendDisplayRequest();
    }

    // Deferred e-Ink rendering (run on loop task, never inside ESP-NOW callback)
    if (pendingPairRender) {
        pendingPairRender = false;
        renderStatusScreen(
            "Paired!",
            "Connected to HueMix-Link.\nRequesting latest display content...",
            false);
        sendDisplayRequest();
    }
    if (pendingRenderMessage && currentMsg.valid) {
        pendingRenderMessage = false;
        renderStatusScreen(currentMsg.title, currentMsg.body, currentMsg.accentRed);
    }
    if (pendingClearScreen) {
        pendingClearScreen = false;
        renderClearScreen();
    }

    // Serial console commands
    if (Serial.available()) {
        char cmd = static_cast<char>(Serial.read());
        switch (cmd) {
            case 'p':
            case 'P':
                sendHello();
                break;
            case 'q':
            case 'Q':
                sendDisplayRequest();
                break;
            case 't':
            case 'T':
                renderStatusScreen("HueMix-Link e-Ink", "Local display test OK.", true);
                break;
            case 'c':
            case 'C':
                renderClearScreen();
                break;
            case 'r':
            case 'R':
                factoryReset();
                break;
            case 'h':
            case 'H':
                printHelp();
                break;
            default:
                break;
        }
    }

    delay(20);
}
