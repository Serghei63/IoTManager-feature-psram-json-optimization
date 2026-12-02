#include "Global.h"
#include "classes/IoTItem.h"

#include "SoftwareSerial.h"
#include "DFRobotDFPlayerMini.h"

#if defined(ESP32)
#include <ArduinoJson.h>
#include <FS.h>
#include <LittleFS.h>
#include <esp_heap_caps.h>
#include <cstring>
#endif

class Mp3 : public IoTItem {
   private:
    SoftwareSerial* mySerial;
    DFRobotDFPlayerMini* myMP3;

    int _currentTrack;
    int _lastState;

#if defined(ESP32)
    static constexpr int MAX_TRACKS = 1000;

    const char* _trackNames[MAX_TRACKS];
    char* _psramPool;
    size_t _psramPoolSize;
    size_t _psramPoolUsed;

    void* allocTrackPsram(size_t size) {
        if (size == 0 || !psramFound()) return nullptr;
        return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }

    void freeTrackPsram(void* ptr) {
        if (ptr) {
            heap_caps_free(ptr);
        }
    }

    void clearTrackNames() {
        for (int i = 0; i < MAX_TRACKS; i++) {
            _trackNames[i] = nullptr;
        }
        if (_psramPool) {
            freeTrackPsram(_psramPool);
            _psramPool = nullptr;
        }
        _psramPoolSize = 0;
        _psramPoolUsed = 0;
    }

    const char* storeTrackNameInPool(const char* name) {
        if (!name || name[0] == '\0' || !_psramPool) return nullptr;
        size_t len = strlen(name) + 1;
        if (_psramPoolUsed + len > _psramPoolSize) return nullptr;

        char* dst = _psramPool + _psramPoolUsed;
        memcpy(dst, name, len);
        _psramPoolUsed += len;
        return dst;
    }

    void loadTrackNamesFromJson(const char* path = "/mp3_tracks.json") {
        clearTrackNames();

        if (!psramFound()) {
            SerialPrint("I", "MP3", "PSRAM not found, using default track numbers");
            return;
        }

        if (!LittleFS.begin(false)) {
            SerialPrint("W", "MP3", "LittleFS not mounted, skip tracks JSON");
            return;
        }

        File file = LittleFS.open(path, "r");
        if (!file) {
            SerialPrint("I", "MP3", "Tracks JSON not found: " + String(path));
            return;
        }

        size_t fileSize = file.size();
        if (fileSize == 0 || fileSize > 262144) {
            file.close();
            SerialPrint("W", "MP3", "Invalid tracks JSON size");
            return;
        }

        char* rawBuf = (char*)allocTrackPsram(fileSize + 1);
        if (!rawBuf) {
            file.close();
            SerialPrint("E", "MP3", "Failed to allocate PSRAM temp buffer for tracks JSON");
            return;
        }

        size_t bytesRead = file.readBytes(rawBuf, fileSize);
        rawBuf[bytesRead] = '\0';
        file.close();

        _psramPoolSize = bytesRead + 2048;
        _psramPool = (char*)allocTrackPsram(_psramPoolSize);
        if (!_psramPool) {
            freeTrackPsram(rawBuf);
            SerialPrint("E", "MP3", "Failed to allocate PSRAM pool for MP3 track names");
            return;
        }

        size_t cap = JSON_OBJECT_SIZE(1024) + bytesRead * 2 + 1024;
        DynamicJsonDocument doc(cap);
        DeserializationError err = deserializeJson(doc, rawBuf);
        freeTrackPsram(rawBuf);

        if (err || !doc.is<JsonObject>()) {
            clearTrackNames();
            SerialPrint("E", "MP3", "Failed to parse tracks JSON: " + String(err.c_str()));
            return;
        }

        int loadedCount = 0;
        JsonObject obj = doc.as<JsonObject>();
        for (JsonPair kv : obj) {
            int trackNum = atoi(kv.key().c_str());
            if (trackNum <= 0 || trackNum >= MAX_TRACKS) continue;
            if (!kv.value().is<const char*>()) continue;

            const char* title = kv.value().as<const char*>();
            const char* stored = storeTrackNameInPool(title);
            if (stored) {
                _trackNames[trackNum] = stored;
                loadedCount++;
            }
        }

        SerialPrint("I", "MP3", "Loaded " + String(loadedCount) + " track names into PSRAM");
    }

    const char* getCustomTrackName(int trackNum) const {
        if (trackNum > 0 && trackNum < MAX_TRACKS) {
            return _trackNames[trackNum];
        }
        return nullptr;
    }
#endif

   public:
    Mp3(String parameters) : IoTItem(parameters) {
        String tmpstr;
        int volumetmp;
        jsonRead(parameters, "pins", tmpstr);
        int pinRx = selectFromMarkerToMarker(tmpstr, ",", 0).toInt();
        int pinTx = selectFromMarkerToMarker(tmpstr, ",", 1).toInt();
        mySerial = new SoftwareSerial(pinRx, pinTx);
        pinMode(pinRx, INPUT);
        pinMode(pinTx, OUTPUT);

        jsonRead(parameters, "volume", volumetmp);

        _currentTrack = -1;
        _lastState = -1;

#if defined(ESP32)
        _psramPool = nullptr;
        _psramPoolSize = 0;
        _psramPoolUsed = 0;
        for (int i = 0; i < MAX_TRACKS; i++) {
            _trackNames[i] = nullptr;
        }
#endif

        if (mySerial) {
            mySerial->begin(9600);
            myMP3 = new DFRobotDFPlayerMini();
        }
        if (myMP3) {
            myMP3->begin(*mySerial);
            myMP3->volume(volumetmp);
            SerialPrint("I", "MP3", "MP3 module initialized, RX: " + String(pinRx) + ", TX: " + String(pinTx));
        }

#if defined(ESP32)
        loadTrackNamesFromJson("/mp3_tracks.json");
#endif
        value.isDecimal = false;
    }

    void doByInterval() override {
        if (!myMP3) return;

        if (myMP3->available()) {
            switch (myMP3->readType()) {
                case DFPlayerPlayFinished:
                    value.valS = F("Play Finished!");
                    regEvent(value.valS, F("Mp3"));
                    _lastState = -1;
                    return;
                case DFPlayerError:
                    value.valS = F("Error!");
                    regEvent(value.valS, F("Mp3"));
                    return;
                default:
                    break;
            }
        }

        static byte queryStep = 0;
        static int tempState = -1;
        static int tempTrack = -1;

        queryStep++;

        if (queryStep == 2 || _lastState == -1) {
            int stateResult = myMP3->readState();
            if (stateResult != -1) {
                tempState = stateResult;
            }
        } else if (queryStep >= 4) {
            queryStep = 0;
            int trackResult = myMP3->readCurrentFileNumber();
            if (trackResult != -1) {
                tempTrack = trackResult;
            }
        }

        if ((tempState != _lastState || tempTrack != _currentTrack) && tempState != -1) {
            _lastState = tempState;
            _currentTrack = tempTrack;

            String statusStr = "";
            const char* customName = nullptr;
#if defined(ESP32)
            customName = getCustomTrackName(_currentTrack);
#endif

            if (_lastState == 1 || _lastState == 513) {
                if (customName != nullptr && customName[0] != '\0') {
                    statusStr = String(customName);
                } else {
                    statusStr = "Playing N" + String(_currentTrack > 0 ? _currentTrack : 1);
                }
            } else if (_lastState == 2 || _lastState == 514) {
                if (customName != nullptr && customName[0] != '\0') {
                    statusStr = "Paused: " + String(customName);
                } else {
                    statusStr = "Paused N" + String(_currentTrack > 0 ? _currentTrack : 1);
                }
            } else if (_lastState == 0 || _lastState == 512) {
                statusStr = F("Stopped");
            } else {
                if (value.valS == F("Play Finished!")) return;
                statusStr = "Status: " + String(_lastState);
            }

            value.valS = statusStr;
            regEvent(value.valS, F("Mp3"));
        }
    }

    IoTValue execute(String command, std::vector<IoTValue>& param) override {
        if (!myMP3) {
            SerialPrint("E", "MP3", "Error: myMP3 is null!");
            return {};
        }

        _lastState = -1;

        if (command == F("playAll")) {
            myMP3->play(1);
            delay(40);
            myMP3->enableLoopAll();
            SerialPrint("I", "MP3", "playAll() executed");
        } else if (command == F("stop")) {
            myMP3->stop();
            SerialPrint("I", "MP3", "stop() executed");
        } else if (command == F("pause")) {
            myMP3->pause();
            SerialPrint("I", "MP3", "pause() executed");
        } else if (command == F("continue") || command == F("start")) {
            myMP3->start();
            SerialPrint("I", "MP3", "start() executed");
        } else if (command == F("next")) {
            myMP3->next();
            SerialPrint("I", "MP3", "next() executed");
        } else if (command == F("previous")) {
            myMP3->previous();
            SerialPrint("I", "MP3", "previous() executed");
        } else if (command == F("randomAll")) {
            myMP3->randomAll();
            SerialPrint("I", "MP3", "randomAll() executed");
        } else if (command == F("reset")) {
            myMP3->reset();
            SerialPrint("I", "MP3", "reset() triggered");
        } else if (command == F("sleep")) {
            myMP3->sleep();
            SerialPrint("I", "MP3", "sleep() triggered");
        } else if (command == F("volume")) {
            if (param.size() >= 1) {
                int vol = param[0].valD;
                if (vol < 0) vol = 0;
                if (vol > 30) vol = 30;
                delay(10);
                myMP3->volume(vol);
                SerialPrint("I", "MP3", "volume() Set to: " + String(vol));
            }
        } else if (command == F("volumeUp")) {
            myMP3->volumeUp();
            SerialPrint("I", "MP3", "volumeUp() executed");
        } else if (command == F("volumeDown")) {
            myMP3->volumeDown();
            SerialPrint("I", "MP3", "volumeDown() executed");
        } else if (command == F("EQ")) {
            if (param.size() >= 1) {
                int eq = param[0].valD;
                myMP3->EQ(eq);
                SerialPrint("I", "MP3", "EQ set to: " + String(eq));
            }
        } else if (command == F("playFolder")) {
            if (param.size() >= 2) {
                int folder = param[0].valD;
                int file = param[1].valD;
                myMP3->playFolder(folder, file);
                SerialPrint("I", "MP3", "playFolder() Folder: " + String(folder) + ", File: " + String(file));
            }
        } else if (command == F("loopFolder")) {
            if (param.size() >= 1) {
                int folder = param[0].valD;
                myMP3->loopFolder(folder);
                SerialPrint("I", "MP3", "loopFolder() Folder: " + String(folder));
            }
        } else if (command == F("playMp3Folder")) {
            if (param.size() >= 1) {
                int file = param[0].valD;
                myMP3->playMp3Folder(file);
                SerialPrint("I", "MP3", "playMp3Folder() File: " + String(file));
            }
        } else if (command == F("advertise")) {
            if (param.size() >= 1) {
                int file = param[0].valD;
                myMP3->advertise(file);
                SerialPrint("I", "MP3", "advertise() Notification file: " + String(file));
            }
        } else if (command == F("stopAdvertise")) {
            myMP3->stopAdvertise();
            SerialPrint("I", "MP3", "stopAdvertise() executed");
        } else if (command == F("loop")) {
            if (param.size() >= 1) {
                int file = param[0].valD;
                myMP3->loop(file);
                SerialPrint("I", "MP3", "loop() single file: " + String(file));
            }
        } else if (command == F("readVolume")) {
            int currentVol = myMP3->readVolume();
            SerialPrint("I", "MP3", "Read volume: " + String(currentVol));
            return {};
        } else if (command == F("readState")) {
            int state = myMP3->readState();
            return {};
        } else if (command == F("readFileCountsInFolder")) {
            if (param.size() >= 1) {
                int folder = param[0].valD;
                int counts = myMP3->readFileCountsInFolder(folder);
                return {};
            }
        } else if (command == F("readFileCounts")) {
            int counts = myMP3->readFileCounts();
            return {};
        } else if (command == F("readCurrentFileNumber")) {
            int num = myMP3->readCurrentFileNumber();
            return {};
        }

        return {};
    }

    ~Mp3() {
#if defined(ESP32)
        clearTrackNames();
#endif
    }
};

void* getAPI_Mp3(String subtype, String param) {
    if (subtype == F("Mp3")) {
        return new Mp3(param);
    } else {
        return nullptr;
    }
}

/*
* В data_svelte залить файл mp3_tracks.json с перечнем названий треков . Количество от 1 до 999.
* Названия не должны повторяться. Формат файла 
* {
*  "1": "1234",
*  "2": "Lifetime",
*  "3": "Snakehawke",
*  "4": "The Shield Of Gods",
*  "13":"2345",
*  "20": "3456",
*  "21": "7654"
* }
*  где 1 - номер трека по порядку и название композиции.
*
* Если файла нет или нет порядкового номера , то будет выводится просто номер трека.
* При первом совпадении плейлист будет перенесён в PSRAM.
* Не требуется бесконечное приравнивания имён треков в сценарии. 
*
*/