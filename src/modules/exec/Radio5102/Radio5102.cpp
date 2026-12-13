/*
#include "Global.h"
#include "classes/IoTItem.h"
#include <WiFi.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/portmacro.h"
#include "esp_task_wdt.h"

// Библиотека schreibfaul1/ESP32-audioI2S (ветка для Arduino-ESP32 2.x)
#include "Audio.h"

class Radio5102;
static Radio5102* s_activeRadioInstance = nullptr;

class Radio5102 : public IoTItem {
private:
    // Пины по умолчанию: LCK -> 15, DIN -> 16, BCK -> 21, XSMT -> -1
    int _wclk = 15; // LCK (LRC) на PCM5102
    int _dout = 16; // DIN на PCM5102
    int _bclk = 21; // BCK на PCM5102
    int _xsmt = -1; // XSMT (Soft Mute) опционально

    int _volume = 70; // 0..100%
    uint32_t _retryDelayMs = 2000;
    String _url = "";
    String _stationName = "Stopped";

    // Буферы метаданных для безопасной передачи в основной loop()
    String _currentTrack = "";
    String _pendingTrack = "";
    volatile bool _trackChanged = false;

    String _mainPendingValue = "";
    String _mainPendingInfo = "";
    volatile bool _mainHasPending = false;

    Audio* _audio = nullptr;

    TaskHandle_t _radioTaskHandle = nullptr;
    SemaphoreHandle_t _audioMutex = nullptr;
    SemaphoreHandle_t _taskExitedSem = nullptr;
    portMUX_TYPE _mux = portMUX_INITIALIZER_UNLOCKED;

    volatile bool _shouldPlay     = false;
    volatile bool _needsConnect   = false;
    volatile bool _needsStop      = false;
    volatile bool _needsVolume    = false;
    volatile bool _taskRunning    = true;
    uint32_t _nextRetryAtMs       = 0;

    void setMute(bool mute) {
        if (_xsmt >= 0) {
            digitalWrite(_xsmt, mute ? LOW : HIGH);
        }
    }

    uint8_t percentToAudioVol(int percent) const {
        if (percent <= 0) return 0;
        if (percent >= 100) return 21;
        return (uint8_t)((percent * 21 + 50) / 100);
    }

    int parsePinOrDefault(const String& token, int defaultPin) {
        String s = token;
        s.trim();
        if (s.length() == 0) return defaultPin;
        for (size_t i = 0; i < s.length(); i++) {
            if (i == 0 && s[i] == '-') continue;
            if (!isDigit(s[i])) return defaultPin;
        }
        return s.toInt();
    }

    static bool isGarbageMetadata(const String& title) {
        if (title.length() == 0 || title == "0") return true;
        if (title.startsWith("{") || title.startsWith("[")) return true;
        if (title.indexOf("\"errorCode\"") != -1 || title.indexOf("\"status\"") != -1) return true;
        return false;
    }

    void queueMainEvent(const String& val, const String& info) {
        portENTER_CRITICAL(&_mux);
        _mainPendingValue = val;
        _mainPendingInfo = info;
        _mainHasPending = true;
        portEXIT_CRITICAL(&_mux);
    }

    void publishTrackInMainLoop() {
        String trackToSend;
        bool hasUpdate = false;

        portENTER_CRITICAL(&_mux);
        if (_trackChanged) {
            trackToSend = _pendingTrack;
            _trackChanged = false;
            hasUpdate = true;
        }
        portEXIT_CRITICAL(&_mux);

        if (hasUpdate) {
            Serial.printf("[PCM5102] Track -> Event & WS: %s\n", trackToSend.c_str());
            value.isDecimal = false;
            value.valS = trackToSend;
            regEvent(trackToSend, "track", false, true);
        }
    }

    void publishMainPendingIfAny() {
        String valToSend;
        String infoToSend;
        bool hasMsg = false;

        portENTER_CRITICAL(&_mux);
        if (_mainHasPending) {
            valToSend = _mainPendingValue;
            infoToSend = _mainPendingInfo;
            _mainHasPending = false;
            hasMsg = true;
        }
        portEXIT_CRITICAL(&_mux);

        if (hasMsg) {
            value.isDecimal = false;
            value.valS = valToSend;
            regEvent(valToSend, infoToSend, false, true);
        }
    }

    void scheduleRetry() {
        portENTER_CRITICAL(&_mux);
        if (_shouldPlay && _url.length() > 0 && _nextRetryAtMs == 0) {
            _nextRetryAtMs = millis() + _retryDelayMs;
            Serial.printf("[PCM5102] Reconnect scheduled in %u ms\n", (unsigned)_retryDelayMs);
            _retryDelayMs = (_retryDelayMs * 2 > 15000) ? 15000 : (_retryDelayMs * 2);
        }
        portEXIT_CRITICAL(&_mux);
    }

    void requestConnect(const String& url, const String& station) {
        portENTER_CRITICAL(&_mux);
        if (url.length() > 0) _url = url;
        if (station.length() > 0) _stationName = station;
        _currentTrack = "";
        _pendingTrack = "";
        _trackChanged = false;
        _retryDelayMs = 2000;
        _nextRetryAtMs = 0;
        _shouldPlay = true;
        _needsStop = false;
        _needsConnect = true;
        portEXIT_CRITICAL(&_mux);
    }

    void requestStop() {
        portENTER_CRITICAL(&_mux);
        _currentTrack = "";
        _pendingTrack = "";
        _trackChanged = false;
        _retryDelayMs = 2000;
        _nextRetryAtMs = 0;
        _shouldPlay = false;
        _needsConnect = false;
        _needsStop = true;
        portEXIT_CRITICAL(&_mux);
    }

    static void radioWorker(void* pvParameters) {
        Radio5102* self = static_cast<Radio5102*>(pvParameters);
        esp_task_wdt_delete(NULL);

        if (xSemaphoreTake(self->_audioMutex, portMAX_DELAY) == pdTRUE) {
            self->_audio = new Audio();
            self->_audio->setPinout(self->_bclk, self->_wclk, self->_dout);
            self->_audio->setVolume(self->percentToAudioVol(self->_volume));
            xSemaphoreGive(self->_audioMutex);
        }

        while (self->_taskRunning) {
            bool doStop = false;
            bool doConnect = false;
            bool doVol = false;
            String targetUrl;
            int targetVol = 0;
            uint32_t retryAt = 0;

            portENTER_CRITICAL(&self->_mux);
            doStop = self->_needsStop;
            if (doStop) {
                self->_needsStop = false;
                self->_needsConnect = false;
            } else {
                doConnect = self->_needsConnect;
                if (doConnect) self->_needsConnect = false;
            }
            doVol = self->_needsVolume;
            self->_needsVolume = false;
            targetUrl = self->_url;
            targetVol = self->_volume;
            retryAt = self->_nextRetryAtMs;
            portEXIT_CRITICAL(&self->_mux);

            if (!doStop && !doConnect && retryAt > 0 && (int32_t)(millis() - retryAt) >= 0) {
                portENTER_CRITICAL(&self->_mux);
                self->_nextRetryAtMs = 0;
                if (self->_shouldPlay && self->_url.length() > 0) {
                    doConnect = true;
                    targetUrl = self->_url;
                }
                portEXIT_CRITICAL(&self->_mux);
            }

            if (xSemaphoreTake(self->_audioMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (self->_audio) {
                    if (doVol) {
                        self->_audio->setVolume(self->percentToAudioVol(targetVol));
                        if (targetVol == 0) {
                            self->setMute(true);
                        } else if (self->_shouldPlay) {
                            self->setMute(false);
                        }
                    }

                    if (doStop) {
                        self->setMute(true);
                        self->_audio->stopSong();
                        Serial.println("[PCM5102] Playback stopped");
                    } else if (doConnect) {
                        self->setMute(true);
                        self->_audio->stopSong();

                        if (targetUrl.length() > 0 && WiFi.status() == WL_CONNECTED) {
                            Serial.printf("[PCM5102] Connecting to: %s\n", targetUrl.c_str());
                            if (self->_audio->connecttohost(targetUrl.c_str())) {
                                if (targetVol > 0) self->setMute(false);
                            } else {
                                Serial.println("[PCM5102] connecttohost failed!");
                                self->scheduleRetry();
                            }
                        } else {
                            Serial.println("[PCM5102] No Wi-Fi or empty URL");
                            self->scheduleRetry();
                        }
                    }

                    self->_audio->loop();

                    if (self->_shouldPlay && !doConnect && retryAt == 0 && !self->_audio->isRunning()) {
                        Serial.println("[PCM5102] Stream stopped unexpectedly");
                        self->setMute(true);
                        self->scheduleRetry();
                    }
                }
                xSemaphoreGive(self->_audioMutex);
            }

            vTaskDelay(self->_shouldPlay ? 1 : pdMS_TO_TICKS(30));
        }

        if (xSemaphoreTake(self->_audioMutex, portMAX_DELAY) == pdTRUE) {
            self->setMute(true);
            if (self->_audio) {
                self->_audio->stopSong();
                delete self->_audio;
                self->_audio = nullptr;
            }
            xSemaphoreGive(self->_audioMutex);
        }

        if (self->_taskExitedSem) {
            xSemaphoreGive(self->_taskExitedSem);
        }
        vTaskDelete(nullptr);
    }

public:
    Radio5102(String parameters) : IoTItem(parameters) {
        s_activeRadioInstance = this;
        _audioMutex = xSemaphoreCreateMutex();
        _taskExitedSem = xSemaphoreCreateBinary();

        String pins;
        if (jsonRead(parameters, "pins", pins) && pins.length() > 0) {
            _wclk = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 0), 15);
            _dout = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 1), 16);
            _bclk = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 2), 21);
            _xsmt = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 3), -1);
           }
if (_xsmt >= 0) {
pinMode(_xsmt, OUTPUT);
setMute(true);
}
jsonRead(parameters, "volume", _volume);
xTaskCreatePinnedToCore(
Radio5102::radioWorker,
"PCM5102AudioTask",
8192,
this,
12,
&_radioTaskHandle,
0
);
}
~Radio5102() {
_taskRunning = false;
if (s_activeRadioInstance == this) {
s_activeRadioInstance = nullptr;
}
requestStop();
if (_taskExitedSem && _radioTaskHandle) {
xSemaphoreTake(_taskExitedSem, pdMS_TO_TICKS(2000));
}
if (_audioMutex) {
vSemaphoreDelete(_audioMutex);
_audioMutex = nullptr;
}
if (_taskExitedSem) {
vSemaphoreDelete(_taskExitedSem);
_taskExitedSem = nullptr;
}
_radioTaskHandle = nullptr;
}
// Публичные обработчики для глобальных C-колбэков библиотеки
void onStreamTitle(const char* rawTitle) {
if (!_taskRunning || !rawTitle || !rawTitle[0]) return;
String title(rawTitle);
title.trim();
if (title.startsWith("Title:")) {
title = title.substring(6);
title.trim();
}
if (isGarbageMetadata(title)) return;
portENTER_CRITICAL(&_mux);
if (title != _currentTrack) {
_currentTrack = title;
_pendingTrack = title;
_trackChanged = true;
}
portEXIT_CRITICAL(&_mux);
}
void onStreamInfo(const char* info) {
if (!_taskRunning || !info) return;
Serial.printf("[PCM5102 Info] %s\n", info);
if (strstr(info, "syncword") != nullptr || strstr(info, "Audio-Length") != nullptr || strstr(info, "BitRate") != nullptr) {
portENTER_CRITICAL(&_mux);
_retryDelayMs = 2000;
portEXIT_CRITICAL(&_mux);
}
}
void onStreamEof(const char* info) {
if (!_taskRunning) return;
Serial.printf("[PCM5102 EOF] %s\n", info ? info : "");
if (_shouldPlay) {
scheduleRetry();
}
}
void loop() override {
IoTItem::loop();
publishMainPendingIfAny();
publishTrackInMainLoop();
}
void doByInterval() override {}
          void onModuleOrder(String &key, String &value) override {
        std::vector<IoTValue> emptyParams;
        if (key == "play") {
            execute("play", emptyParams);
        } else if (key == "stop") {
            execute("stop", emptyParams);
        } else if (key == "volume") {
            std::vector<IoTValue> params;
            IoTValue val;
            val.isDecimal = true;
            val.valD = value.toInt();
            params.push_back(val);
            execute("volume", params);
        }
    }
        IoTValue execute(String command, std::vector<IoTValue> &param) override {
        if (command == "play") {
            String nextUrl = _url;
            String nextStation = _stationName;

            if (param.size() > 0 && param[0].valS.length() > 0) {
                nextUrl = param[0].valS;
            }
            if (param.size() > 1 && param[1].valS.length() > 0) {
                nextStation = param[1].valS;
            }

            if (WiFi.status() != WL_CONNECTED) {
                SerialPrint("E", F("Radio1334"), "Connect failed: Wi-Fi not ready!");
                return {};
            }

            if (nextUrl.length() > 0) {
                requestConnect(nextUrl, nextStation);
                value.isDecimal = false;
                value.valS = nextStation;
                regEvent(nextStation, "title", false, true);
            }
        }
        else if (command == "stop") {
            requestStop();
            _stationName = "Stopped";
            value.isDecimal = false;
            value.valS = _stationName;
            regEvent(_stationName, "title", false, true);
        }
          else if (command == "volume") {
if (param.size() > 0) {
int newVol = constrain((int)param[0].valD, 0, 100);
portENTER_CRITICAL(&_mux);
_volume = newVol;
_needsVolume = true;
portEXIT_CRITICAL(&_mux);
}
}
        return {};
    }
};
// Глобальные колбэки для ESP32-audioI2S (переопределяют weak-символы библиотеки)
void audio_showstreamtitle(const char* info) {
if (s_activeRadioInstance) {
s_activeRadioInstance->onStreamTitle(info);
}
}
void audio_id3data(const char* info) {
if (s_activeRadioInstance && info && strstr(info, "Title:") != nullptr) {
s_activeRadioInstance->onStreamTitle(info);
}
}
void audio_info(const char* info) {
if (s_activeRadioInstance) {
s_activeRadioInstance->onStreamInfo(info);
}
}
void audio_eof_mp3(const char* info) {
if (s_activeRadioInstance) {
s_activeRadioInstance->onStreamEof(info);
}
}
void* getAPI_Radio5102(String subtype, String param) {
if (subtype == F("Radio5102")) {
return new Radio5102(param);
}
return nullptr;
}            
*/

#include "Global.h"
#include "classes/IoTItem.h"
#include <WiFi.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/portmacro.h"
#include "esp_task_wdt.h"

// Библиотека schreibfaul1/ESP32-audioI2S (ветка 2.0.0 для Arduino-ESP32 2.x)
#include "Audio.h"

class Radio5102;
static Radio5102* s_activeRadioInstance = nullptr;

class Radio5102 : public IoTItem {
private:
    // Пины по умолчанию: LCK -> 15, DIN -> 16, BCK -> 21, XSMT -> -1
    int _wclk = 15; // LCK (LRC) на PCM5102
    int _dout = 16; // DIN на PCM5102
    int _bclk = 21; // BCK на PCM5102
    int _xsmt = -1; // XSMT (Soft Mute) опционально

    int _volume = 70; // 0..100%
    uint32_t _retryDelayMs = 2000;
    String _url = "";
    String _stationName = "Stopped";

    // Буферы метаданных для безопасной передачи в основной loop()
    String _currentTrack = "";
    String _pendingTrack = "";
    volatile bool _trackChanged = false;

    String _mainPendingValue = "";
    String _mainPendingInfo = "";
    volatile bool _mainHasPending = false;

    Audio* _audio = nullptr;

    TaskHandle_t _radioTaskHandle = nullptr;
    SemaphoreHandle_t _audioMutex = nullptr;
    SemaphoreHandle_t _taskExitedSem = nullptr;
    portMUX_TYPE _mux = portMUX_INITIALIZER_UNLOCKED;

    volatile bool _shouldPlay     = false;
    volatile bool _needsConnect   = false;
    volatile bool _needsStop      = false;
    volatile bool _needsVolume    = false;
    volatile bool _taskRunning    = true;
    uint32_t _nextRetryAtMs       = 0;

    void setMute(bool mute) {
        if (_xsmt >= 0) {
            digitalWrite(_xsmt, mute ? LOW : HIGH);
        }
    }

    uint8_t percentToAudioVol(int percent) const {
        if (percent <= 0) return 0;
        if (percent >= 100) return 21;
        return (uint8_t)((percent * 21 + 50) / 100);
    }

    int parsePinOrDefault(const String& token, int defaultPin) {
        String s = token;
        s.trim();
        if (s.length() == 0) return defaultPin;
        for (size_t i = 0; i < s.length(); i++) {
            if (i == 0 && s[i] == '-') continue;
            if (!isDigit(s[i])) return defaultPin;
        }
        return s.toInt();
    }

    static bool isGarbageMetadata(const String& title) {
        if (title.length() == 0 || title == "0") return true;
        if (title.startsWith("{") || title.startsWith("[")) return true;
        if (title.indexOf("\"errorCode\"") != -1 || title.indexOf("\"status\"") != -1) return true;
        return false;
    }

    void queueMainEvent(const String& val, const String& info) {
        portENTER_CRITICAL(&_mux);
        _mainPendingValue = val;
        _mainPendingInfo = info;
        _mainHasPending = true;
        portEXIT_CRITICAL(&_mux);
    }

    void publishTrackInMainLoop() {
        String trackToSend;
        bool hasUpdate = false;

        portENTER_CRITICAL(&_mux);
        if (_trackChanged) {
            trackToSend = _pendingTrack;
            _trackChanged = false;
            hasUpdate = true;
        }
        portEXIT_CRITICAL(&_mux);

        if (hasUpdate) {
            Serial.printf("[PCM5102] Track -> Event & WS: %s\n", trackToSend.c_str());
            value.isDecimal = false;
            value.valS = trackToSend;
            regEvent(trackToSend, "track", false, true);
        }
    }

    void publishMainPendingIfAny() {
        String valToSend;
        String infoToSend;
        bool hasMsg = false;

        portENTER_CRITICAL(&_mux);
        if (_mainHasPending) {
            valToSend = _mainPendingValue;
            infoToSend = _mainPendingInfo;
            _mainHasPending = false;
            hasMsg = true;
        }
        portEXIT_CRITICAL(&_mux);

        if (hasMsg) {
            value.isDecimal = false;
            value.valS = valToSend;
            regEvent(valToSend, infoToSend, false, true);
        }
    }

    void scheduleRetry() {
        portENTER_CRITICAL(&_mux);
        if (_shouldPlay && _url.length() > 0 && _nextRetryAtMs == 0) {
            _nextRetryAtMs = millis() + _retryDelayMs;
            Serial.printf("[PCM5102] Reconnect scheduled in %u ms\n", (unsigned)_retryDelayMs);
            _retryDelayMs = (_retryDelayMs * 2 > 15000) ? 15000 : (_retryDelayMs * 2);
        }
        portEXIT_CRITICAL(&_mux);
    }

    void requestConnect(const String& url, const String& station) {
        portENTER_CRITICAL(&_mux);
        if (url.length() > 0) _url = url;
        if (station.length() > 0) _stationName = station;
        _currentTrack = "";
        _pendingTrack = "";
        _trackChanged = false;
        _retryDelayMs = 2000;
        _nextRetryAtMs = 0;
        _shouldPlay = true;
        _needsStop = false;
        _needsConnect = true;
        portEXIT_CRITICAL(&_mux);
    }

    void requestStop() {
        portENTER_CRITICAL(&_mux);
        _currentTrack = "";
        _pendingTrack = "";
        _trackChanged = false;
        _retryDelayMs = 2000;
        _nextRetryAtMs = 0;
        _shouldPlay = false;
        _needsConnect = false;
        _needsStop = true;
        portEXIT_CRITICAL(&_mux);
    }

    static void radioWorker(void* pvParameters) {
        Radio5102* self = static_cast<Radio5102*>(pvParameters);
        esp_task_wdt_delete(NULL);

        if (xSemaphoreTake(self->_audioMutex, portMAX_DELAY) == pdTRUE) {
            self->_audio = new Audio();
            self->_audio->setBufsize(0, 512 * 1024); // Буфер 512 КБ в PSRAM
            self->_audio->setPinout(self->_bclk, self->_wclk, self->_dout);
            self->_audio->setVolume(self->percentToAudioVol(self->_volume));
            xSemaphoreGive(self->_audioMutex);
        }

        while (self->_taskRunning) {
            bool doStop = false;
            bool doConnect = false;
            bool doVol = false;
            String targetUrl;
            int targetVol = 0;
            uint32_t retryAt = 0;

            portENTER_CRITICAL(&self->_mux);
            doStop = self->_needsStop;
            if (doStop) {
                self->_needsStop = false;
                self->_needsConnect = false;
            } else {
                doConnect = self->_needsConnect;
                if (doConnect) self->_needsConnect = false;
            }
            doVol = self->_needsVolume;
            self->_needsVolume = false;
            targetUrl = self->_url;
            targetVol = self->_volume;
            retryAt = self->_nextRetryAtMs;
            portEXIT_CRITICAL(&self->_mux);

            if (!doStop && !doConnect && retryAt > 0 && (int32_t)(millis() - retryAt) >= 0) {
                portENTER_CRITICAL(&self->_mux);
                self->_nextRetryAtMs = 0;
                if (self->_shouldPlay && self->_url.length() > 0) {
                    doConnect = true;
                    targetUrl = self->_url;
                }
                portEXIT_CRITICAL(&self->_mux);
            }

            if (xSemaphoreTake(self->_audioMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                if (self->_audio) {
                    if (doVol) {
                        self->_audio->setVolume(self->percentToAudioVol(targetVol));
                        if (targetVol == 0) {
                            self->setMute(true);
                        } else if (self->_shouldPlay) {
                            self->setMute(false);
                        }
                    }

                    if (doStop) {
                        self->setMute(true);
                        self->_audio->stopSong();
                        Serial.println("[PCM5102] Playback stopped");
                    } else if (doConnect) {
                        self->setMute(true);
                        self->_audio->stopSong();

                        if (targetUrl.length() > 0 && WiFi.status() == WL_CONNECTED) {
                            Serial.printf("[PCM5102] Connecting to: %s\n", targetUrl.c_str());
                            if (self->_audio->connecttohost(targetUrl.c_str())) {
                                vTaskDelay(pdMS_TO_TICKS(40));
                                if (targetVol > 0) self->setMute(false);
                            } else {
                                Serial.println("[PCM5102] connecttohost failed!");
                                self->scheduleRetry();
                            }
                        } else {
                            Serial.println("[PCM5102] No Wi-Fi or empty URL");
                            self->scheduleRetry();
                        }
                    }

                    self->_audio->loop();

                    if (self->_shouldPlay && !doConnect && retryAt == 0 && !self->_audio->isRunning()) {
                        Serial.println("[PCM5102] Stream stopped unexpectedly");
                        self->setMute(true);
                        self->scheduleRetry();
                    }
                }
                xSemaphoreGive(self->_audioMutex);
            }

            vTaskDelay(self->_shouldPlay ? 1 : pdMS_TO_TICKS(30));
        }

        if (xSemaphoreTake(self->_audioMutex, portMAX_DELAY) == pdTRUE) {
            self->setMute(true);
            if (self->_audio) {
                self->_audio->stopSong();
                delete self->_audio;
                self->_audio = nullptr;
            }
            xSemaphoreGive(self->_audioMutex);
        }

        if (self->_taskExitedSem) {
            xSemaphoreGive(self->_taskExitedSem);
        }
        vTaskDelete(nullptr);
    }

public:
    Radio5102(String parameters) : IoTItem(parameters) {
        s_activeRadioInstance = this;
        _audioMutex = xSemaphoreCreateMutex();
        _taskExitedSem = xSemaphoreCreateBinary();

        String pins;
        if (jsonRead(parameters, "pins", pins) && pins.length() > 0) {
            _wclk = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 0), 15);
            _dout = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 1), 16);
            _bclk = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 2), 21);
            _xsmt = parsePinOrDefault(selectFromMarkerToMarker(pins, ",", 3), -1);
        }

        if (_xsmt >= 0) {
            pinMode(_xsmt, OUTPUT);
            setMute(true);
        }

        jsonRead(parameters, "volume", _volume);

        // Запуск на Ядре 1 с приоритетом 5 для исключения конфликтов с Wi-Fi
        xTaskCreatePinnedToCore(
            Radio5102::radioWorker,
            "PCM5102AudioTask",
            8192,
            this,
            5,
            &_radioTaskHandle,
            1
        );
    }

    ~Radio5102() {
        _taskRunning = false;
        if (s_activeRadioInstance == this) {
            s_activeRadioInstance = nullptr;
        }
        requestStop();

        if (_taskExitedSem && _radioTaskHandle) {
            xSemaphoreTake(_taskExitedSem, pdMS_TO_TICKS(2000));
        }
        if (_audioMutex) {
            vSemaphoreDelete(_audioMutex);
            _audioMutex = nullptr;
        }
        if (_taskExitedSem) {
            vSemaphoreDelete(_taskExitedSem);
            _taskExitedSem = nullptr;
        }
        _radioTaskHandle = nullptr;
    }

    // Публичные обработчики для глобальных C-колбэков библиотеки
    void onStreamTitle(const char* rawTitle) {
        if (!_taskRunning || !rawTitle || !rawTitle[0]) return;
        String title(rawTitle);
        title.trim();

        if (title.startsWith("Title:")) {
            title = title.substring(6);
            title.trim();
        }

        if (isGarbageMetadata(title)) return;

        portENTER_CRITICAL(&_mux);
        if (title != _currentTrack) {
            _currentTrack = title;
            _pendingTrack = title;
            _trackChanged = true;
        }
        portEXIT_CRITICAL(&_mux);
    }

    void onStreamInfo(const char* info) {
        if (!_taskRunning || !info) return;
        Serial.printf("[PCM5102 Info] %s\n", info);
        if (strstr(info, "syncword") != nullptr || strstr(info, "Audio-Length") != nullptr || strstr(info, "BitRate") != nullptr) {
            portENTER_CRITICAL(&_mux);
            _retryDelayMs = 2000;
            portEXIT_CRITICAL(&_mux);
        }
    }

    void onStreamEof(const char* info) {
        if (!_taskRunning) return;
        Serial.printf("[PCM5102 EOF] %s\n", info ? info : "");
        if (_shouldPlay) {
            scheduleRetry();
        }
    }

    void loop() override {
        IoTItem::loop();
        publishMainPendingIfAny();
        publishTrackInMainLoop();
    }

    void doByInterval() override {}

    void onModuleOrder(String &key, String &value) override {
        std::vector<IoTValue> emptyParams;
        if (key == "play") {
            execute("play", emptyParams);
        } else if (key == "stop") {
            execute("stop", emptyParams);
        } else if (key == "volume") {
            std::vector<IoTValue> params;
            IoTValue val;
            val.isDecimal = true;
            val.valD = value.toInt();
            params.push_back(val);
            execute("volume", params);
        }
    }

    IoTValue execute(String command, std::vector<IoTValue> &param) override {
        if (command == "play") {
            String nextUrl = _url;
            String nextStation = _stationName;

            if (param.size() > 0 && param[0].valS.length() > 0) {
                nextUrl = param[0].valS;
            }
            if (param.size() > 1 && param[1].valS.length() > 0) {
                nextStation = param[1].valS;
            }

            if (WiFi.status() != WL_CONNECTED) {
                SerialPrint("E", F("Radio5102"), "Connect failed: Wi-Fi not ready!");
                return {};
            }

            if (nextUrl.length() > 0) {
                requestConnect(nextUrl, nextStation);
                value.isDecimal = false;
                value.valS = nextStation;
                regEvent(nextStation, "title", false, true);
            }
        } else if (command == "stop") {
            requestStop();
            _stationName = "Stopped";
            value.isDecimal = false;
            value.valS = _stationName;
            regEvent(_stationName, "title", false, true);
        } else if (command == "volume") {
            if (param.size() > 0) {
                int newVol = constrain((int)param[0].valD, 0, 100);
                portENTER_CRITICAL(&_mux);
                _volume = newVol;
                _needsVolume = true;
                portEXIT_CRITICAL(&_mux);
            }
        }
        return {};
    }
};

        // Глобальные колбэки для ESP32-audioI2S (переопределяют weak-символы библиотеки)
    void audio_showstreamtitle(const char* info) {
        if (s_activeRadioInstance) {
            s_activeRadioInstance->onStreamTitle(info);
        }
    }

    void audio_id3data(const char* info) {
        if (s_activeRadioInstance && info && strstr(info, "Title:") != nullptr) {
            s_activeRadioInstance->onStreamTitle(info);
        }
    }

    void audio_info(const char* info) {
        if (s_activeRadioInstance) {
            s_activeRadioInstance->onStreamInfo(info);
        }
    }

    void audio_eof_mp3(const char* info) {
        if (s_activeRadioInstance) {
            s_activeRadioInstance->onStreamEof(info);
        }
    }

    void* getAPI_Radio5102(String subtype, String param) {
        if (subtype == F("Radio5102")) {
            return new Radio5102(param);
        }
        return nullptr;
    }

/*
pcm.play("http://pub0201.101.ru:8000/stream/pro/aac/64/192", "Golden 70") — переключит на джаз с соответствующей надписью.

pcm.stop() — остановит воспроизведение, а на экране появится «Stopped».
pcm.volume(0..100) — изменит громкость, при 0 будет включен режим mute.
*/