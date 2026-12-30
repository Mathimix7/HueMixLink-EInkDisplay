#pragma once

#include <Arduino.h>
#include <SPI.h>
#include <Adafruit_GFX.h>

// Color constants matching Adafruit_GFX / GxEPD2 style
constexpr uint16_t EPD_WHITE = 0;
constexpr uint16_t EPD_BLACK = 1;
constexpr uint16_t EPD_RED   = 2;

// Direct port of epd7in5bc.py (800x480 3-color Black/White/Red)
// backed by Adafruit_GFX for easy text & shape drawing.
class Epd7in5bc : public Adafruit_GFX {
public:
    static constexpr int16_t EPD_WIDTH  = 800;
    static constexpr int16_t EPD_HEIGHT = 480;
    static constexpr size_t  BUF_SIZE   = (EPD_WIDTH / 8) * EPD_HEIGHT; // 48,000 bytes

    Epd7in5bc(int cs, int dc, int rst, int busy, int pwr, int sck, int mosi)
        : Adafruit_GFX(EPD_WIDTH, EPD_HEIGHT),
          _cs(cs), _dc(dc), _rst(rst), _busy(busy), _pwr(pwr), _sck(sck), _mosi(mosi) {}

    ~Epd7in5bc() {
        free(_blackBuf);
        free(_redBuf);
    }

    bool begin() {
        if (!_blackBuf) _blackBuf = static_cast<uint8_t*>(malloc(BUF_SIZE));
        if (!_redBuf)   _redBuf   = static_cast<uint8_t*>(malloc(BUF_SIZE));
        if (!_blackBuf || !_redBuf) {
            Serial.printf("[EPD] Buffer allocation failed! Free heap: %u\n", ESP.getFreeHeap());
            return false;
        }
        clearBuffers();

        // Configure GPIO directions BEFORE any digitalWrite (clean on ESP32 Arduino core 3.x)
        pinMode(_cs, OUTPUT);
        pinMode(_dc, OUTPUT);
        pinMode(_rst, OUTPUT);
        pinMode(_busy, INPUT);

        digitalWrite(_cs, HIGH);
        digitalWrite(_dc, LOW);
        digitalWrite(_rst, HIGH);

        Serial.printf("[EPD] BUSY before PWR ON: %d\n", digitalRead(_busy));

        if (_pwr >= 0) {
            pinMode(_pwr, OUTPUT);
            digitalWrite(_pwr, HIGH);
            delay(100);
            Serial.printf("[EPD] BUSY after PWR ON (GPIO %d HIGH): %d\n", _pwr, digitalRead(_busy));
        }

        SPI.begin(_sck, -1, _mosi, _cs);
        _spiSettings = SPISettings(4000000, MSBFIRST, SPI_MODE0);

        return true;
    }

    void initPanel() {
        if (_pwr >= 0) {
            digitalWrite(_pwr, HIGH);
            delay(50);
        }
        reset();
        Serial.printf("[EPD] BUSY after reset: %d\n", digitalRead(_busy));

        sendCommand(0x01); // POWER_SETTING
        sendData(0x37);
        sendData(0x00);

        sendCommand(0x00); // PANEL_SETTING
        sendData(0xCF);
        sendData(0x08);

        sendCommand(0x30); // PLL_CONTROL
        sendData(0x3A);

        sendCommand(0x82); // VCM_DC_SETTING
        sendData(0x28);

        sendCommand(0x06); // BOOSTER_SOFT_START
        sendData(0xC7);
        sendData(0xCC);
        sendData(0x15);

        sendCommand(0x50); // VCOM AND DATA INTERVAL SETTING
        sendData(0x77);

        sendCommand(0x60); // TCON_SETTING
        sendData(0x22);

        sendCommand(0x65); // FLASH CONTROL
        sendData(0x00);

        sendCommand(0x61); // TCON_RESOLUTION
        sendData(EPD_WIDTH >> 8);
        sendData(EPD_WIDTH & 0xFF);
        sendData(EPD_HEIGHT >> 8);
        sendData(EPD_HEIGHT & 0xFF);

        sendCommand(0xE5); // FLASH MODE
        sendData(0x03);
    }

    void clearBuffers() {
        if (_blackBuf) memset(_blackBuf, 0xFF, BUF_SIZE);
        if (_redBuf)   memset(_redBuf,   0xFF, BUF_SIZE);
    }

    void fillScreen(uint16_t color) override {
        if (!_blackBuf || !_redBuf) return;
        if (color == EPD_BLACK) {
            memset(_blackBuf, 0x00, BUF_SIZE);
            memset(_redBuf,   0xFF, BUF_SIZE);
        } else if (color == EPD_RED) {
            memset(_blackBuf, 0xFF, BUF_SIZE);
            memset(_redBuf,   0x00, BUF_SIZE);
        } else {
            memset(_blackBuf, 0xFF, BUF_SIZE);
            memset(_redBuf,   0xFF, BUF_SIZE);
        }
    }

    void drawPixel(int16_t x, int16_t y, uint16_t color) override {
        if (!_blackBuf || !_redBuf) return;
        if (x < 0 || x >= width() || y < 0 || y >= height()) return;

        // Handle Adafruit_GFX rotation
        int16_t t;
        switch (rotation) {
            case 1:
                t = x;
                x = WIDTH - 1 - y;
                y = t;
                break;
            case 2:
                x = WIDTH - 1 - x;
                y = HEIGHT - 1 - y;
                break;
            case 3:
                t = x;
                x = y;
                y = HEIGHT - 1 - t;
                break;
            default:
                break;
        }

        size_t idx = (static_cast<size_t>(x) + static_cast<size_t>(y) * EPD_WIDTH) >> 3;
        uint8_t bit = 0x80 >> (x & 7);

        if (color == EPD_BLACK) {
            _blackBuf[idx] &= ~bit;
            _redBuf[idx]   |= bit;
        } else if (color == EPD_RED) {
            _blackBuf[idx] |= bit;
            _redBuf[idx]   &= ~bit;
        } else { // EPD_WHITE
            _blackBuf[idx] |= bit;
            _redBuf[idx]   |= bit;
        }
    }

    bool display() {
        if (!_blackBuf || !_redBuf) return false;

        Serial.println("[EPD] Sending black buffer (0x10)...");
        sendCommand(0x10);
        sendDataBuffer(_blackBuf, BUF_SIZE);

        Serial.println("[EPD] Sending red buffer (0x13)...");
        sendCommand(0x13);
        sendDataBuffer(_redBuf, BUF_SIZE);

        Serial.println("[EPD] Power ON (0x04)...");
        sendCommand(0x04);
        if (!waitBusy("PowerOn", 15000)) return false;

        Serial.println("[EPD] Display refresh (0x12)...");
        sendCommand(0x12);
        delay(100);
        return waitBusy("Refresh", 95000);
    }

    bool clear() {
        clearBuffers();
        return display();
    }

    void sleep() {
        Serial.println("[EPD] Power OFF (0x02) & Deep Sleep (0x07)...");
        sendCommand(0x02);
        waitBusy("PowerOff", 15000);

        sendCommand(0x07);
        sendData(0xA5);
        delay(200);

        if (_pwr >= 0) {
            digitalWrite(_pwr, LOW);
        }
    }

private:
    int _cs, _dc, _rst, _busy, _pwr, _sck, _mosi;
    SPISettings _spiSettings;
    uint8_t* _blackBuf = nullptr;
    uint8_t* _redBuf   = nullptr;

    void reset() {
        digitalWrite(_rst, HIGH);
        delay(200);
        digitalWrite(_rst, LOW);
        delay(5);
        digitalWrite(_rst, HIGH);
        delay(200);
    }

    void sendCommand(uint8_t cmd) {
        SPI.beginTransaction(_spiSettings);
        digitalWrite(_dc, LOW);
        digitalWrite(_cs, LOW);
        SPI.transfer(cmd);
        digitalWrite(_cs, HIGH);
        SPI.endTransaction();
    }

    void sendData(uint8_t data) {
        SPI.beginTransaction(_spiSettings);
        digitalWrite(_dc, HIGH);
        digitalWrite(_cs, LOW);
        SPI.transfer(data);
        digitalWrite(_cs, HIGH);
        SPI.endTransaction();
    }

    void sendDataBuffer(const uint8_t* buf, size_t len) {
        SPI.beginTransaction(_spiSettings);
        digitalWrite(_dc, HIGH);
        digitalWrite(_cs, LOW);
        // Send in 4KB chunks so WDT never triggers
        constexpr size_t CHUNK = 4096;
        for (size_t offset = 0; offset < len; offset += CHUNK) {
            size_t n = min(CHUNK, len - offset);
            SPI.writeBytes(buf + offset, n);
            yield();
        }
        digitalWrite(_cs, HIGH);
        SPI.endTransaction();
    }

    bool waitBusy(const char* stage, uint32_t timeoutMs) {
        uint32_t start = millis();
        sendCommand(0x71);
        while (digitalRead(_busy) == LOW) {
            sendCommand(0x71);
            delay(100);
            if (millis() - start > timeoutMs) {
                Serial.printf("[EPD] BUSY timeout during %s (%lu ms, BUSY=%d)\n",
                              stage, static_cast<unsigned long>(millis() - start), digitalRead(_busy));
                return false;
            }
        }
        Serial.printf("[EPD] %s done in %lu ms\n", stage, static_cast<unsigned long>(millis() - start));
        return true;
    }
};
