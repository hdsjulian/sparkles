#include "Arduino.h"
#include "WiFi.h"
#include "Version.h"
#if DEVICE_USED == 4
#include "espnow.h"
#else 
#include "esp_now.h"
#endif

#include "time.h"
#ifndef DEFINE_H
#define DEFINE_H

//LEDHANDLER
#define LEDC_TIMER_12_BIT  8
#define LEDC_BASE_FREQ     5000
#define LEDC_START_DUTY   (0)
#define LEDC_TARGET_DUTY  (4095)
#define LEDC_FADE_TIME    (3000)

//device modes

#define MASTER 0
#define CLIENT 1
#define WEBSERVER 2
#define CLAP_DEVICE 3
#define RASPI_DEVICE 4
#define MUSIC_DEVICE 6
#if DEVICE_MODE != CLIENT
  #define VERSION "1.0.2"
#elif DEVICE_MODE == CLIENT
  #define VERSION "1.0.2"
#endif

#define V1 1
#define V2 2
#define V3 3
#define V4 5

//magic numbers
#define OCTAVE 12
#define OCTAVESONKEYBOARD 8
#define ADMIN_PRESENT_TIMEOUT 60000
#define MIDI_MIN_RANGE 102
#define MIDI_MAX_RANGE 802
#define MIDI_VAL_MIN 0
#define MIDI_VAL_MAX 127
#define MIDI_SAT_MIN 0
#define MIDI_SAT_MAX 255
#define MIDI_MODE 1
#define FREQUENCY_MODE 2
#define INPUT_MODE FREQUENCY_MODE
#define MIDI_HUE 40
#define MIDI_SATURATION 51

#define INSTRUMENT_MIC 0
#define INSTRUMENT_KEYBOARD 1
#define INSTRUMENT_CC 3

//config variables
#define NUM_CLIENTS 200
#define TIMER_FREQUENCY 20
#define TIMER_ARRAY_COUNT 10
#define WIFI_SSID "SPARKLES"
#define WIFI_PASSWORD "sparklesAdmin"
#define OTA_WIFI_SSID "fogscreen"
#define OTA_WIFI_PASSWORD ""
#define OTA_UPDATE_URL "http://192.168.4.1/firmware.bin" // Update URL for OTA updates
#define BATTERY_LOW_THRESHOLD 7.0 // Percentage below which battery is considered low
#define CLAP_TIMEOUT 10000
static constexpr uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
// Chirp waveform, shared between Chirp-Device (emitter) and the client
// correlation template, must stay identical on both sides
#define CHIRP_STEPS 8
#define CHIRP_STEP_MS 3
static constexpr int chirpFrequencies[CHIRP_STEPS] = {1000, 1700, 1200, 2000, 1500, 1100, 1800, 1300};
// One distance calibration is a burst of chirps. Emitter and clients both count
// them off the same calibration broadcast, so chirp n happens at n * period on
// both sides. The period has to cover the client's record window plus its
// correlation and leave the room quiet again before the next chirp.
#define CHIRP_BURST_COUNT 10
#define CHIRP_BURST_PERIOD_MS 500
// Clients compiled before message_log was added to the payload union have sizeof(message_data)==80.
// Their pushToRecvQueue strictly checks len==80 and drops anything else.
// Send exactly this size to stay compatible until all clients are OTA-updated.
static constexpr size_t ESPNOW_CLIENT_COMPAT_SIZE = 80;




#if (DEVICE_USED == V1)
    const int ledPinBlue1 = 20;  // 16 corresponds to GPIO16
    const int ledPinRed1 = 9; // 17 corresponds to GPIO17
    const int ledPinGreen1 = 3;  // 5 corresponds to GPIO5
    const int ledPinGreen2 = 8;
    const int ledPinRed2 = 19;
    const int ledPinBlue2 = 18;

#elif (DEVICE_USED == V2)


    const int ledPinBlue1 = 18;  // 16 corresponds to GPIO16
    const int ledPinRed1 = 38; // 17 cmsgrorresponds to GPIO17
    const int ledPinGreen1 = 8;  // 5 corresponds to GPIO5
    const int ledPinGreen2 = 3;
    const int ledPinRed2 = 9;
    const int ledPinBlue2 = 37;
#elif (DEVICE_USED == V3)
    const int ledPinBlue1 = 17;  // 16 corresponds to GPIO16
    const int ledPinRed1 = 38; // 17 cmsgrorresponds to GPIO17
    const int ledPinGreen1 = 8;  // 5 corresponds to GPIO5
    const int ledPinGreen2 = 3;
    const int ledPinRed2 = 9;
    const int ledPinBlue2 = 37;
#elif (DEVICE_USED == V4)
#define LEDPINBLUE1 17  // 16 corresponds to GPIO16
#define LEDPINBLUE2 37
#define LEDPINRED1 38 // 17 cmsgrorresponds to GPIO17
#define LEDPINRED2 9
#define LEDPINGREEN1 8  // 5 corresponds to GPIO5
#define LEDPINGREEN2 3

#endif


#define BATTERY_PIN 4
#define BATTERY_VOLTS_PER_COUNT (4.2f / 2550.0f) // raw ADC count to cell voltage, 4.2 V reads 2550
#define AUDIO_PIN 5
#define NUM_DEVICES 180
#define NUM_CLAPS 20
static_assert(CHIRP_BURST_COUNT <= NUM_CLAPS, "one measurement slot per chirp of the burst");

#define MSG_ADDRESS 1
#define MSG_TIMER 2
#define MSG_GOT_TIMER 3
#define MSG_STATUS 4
#define MSG_ANIMATION 5
#define MSG_SEND_CLAP_TIMES 6
#define MSG_SYSTEM_STATUS 7
#define MSG_ASK_COMMAND 8
#define MSG_WAIT_FOR_INSTRUCTIONS 9
#define MSG_SLEEP_WAKEUP 10
#define MSG_SYNC 11
#define MSG_CLAP 12
#define MSG_CONFIG_DATA 13
#define MSG_UPDATE_VERSION 14
#define MSG_COMMAND 15
#define MSG_MIDI_PARAMS 16
#define MSG_DARKROOM_PARAMS 17
#define MSG_LOG 18
#define MSG_TIMER_QUERY 19
#define MSG_TIMER_RESPONSE 20
#define MSG_SOUND_DEVICE 21 // clap/chirp device announce, master learns its address from this
#define MSG_MIC_TEST 22 // client's reply to CMD_MIC_TEST, raw ADC statistics
#define MSG_HEALTH 23 // client's reply to CMD_HEALTH_PING, its own vitals
#define MSG_OTA_REQUEST 24 // start an OTA, and the network + url to do it on

#if DEVICE_MODE == MASTER
extern bool g_loggingEnabled;
class MessageHandler;
extern MessageHandler& getMessageHandlerInstance();
#define LOG_I(tag, fmt, ...) do { \
    ESP_LOGI(tag, fmt, ##__VA_ARGS__); \
    if (g_loggingEnabled) { \
        char _logbuf[180]; \
        snprintf(_logbuf, sizeof(_logbuf), "[" tag "] " fmt, ##__VA_ARGS__); \
        getMessageHandlerInstance().sendLogMessage(_logbuf); \
    } \
} while(0)
#else
#define LOG_I(tag, fmt, ...) ESP_LOGI(tag, fmt, ##__VA_ARGS__)
#endif

#define CMD_START_CALIBRATION 1
#define CMD_CONTINUE_CALIBRATION 2
#define CMD_STOP_CALIBRATION 3
#define CMD_END_CALIBRATION 4
#define CMD_ASK_ADMIN_PRESENT 5
#define CMD_SET_ADMIN_PRESENT 6 
#define CMD_SET_ADMIN_NOT_PRESENT 7
#define CMD_MESSAGE 8
#define CMD_TEST_CALIBRATION 9
#define CMD_START_DISTANCE_CALIBRATION 10
#define CMD_CONTINUE_DISTANCE_CALIBRATION 11
#define CMD_END_DISTANCE_CALIBRATION 12
#define CMD_RESET_SYSTEM 13
#define CMD_CANCEL_CALIBRATION 14
#define CMD_REANNOUNCE 15
#define CMD_OTA_UPDATE 16
#define CMD_TEST_MODE_ON      17
#define CMD_TEST_MODE_OFF     18
#define CMD_SET_MAX_DISTANCE  19
#define CMD_MIC_TEST          20
#define CMD_HEALTH_PING       21
#define CMD_TEST_CHIRP        22 // one chirp, no timestamps, no measurement — just the sound




enum activeStatus {
  ACTIVE, 
  INACTIVE, 
  WAITING, 
  SETTING_TIMER, 
  DEAD,
  UNREACHABLE

};


enum animationEnum {
    OFF,
    FLASH,
    BLINK,
    BATTERY_BLINK,
    CANDLE,
    SYNC_ASYNC_BLINK,
    SYNC_BLINK,
    SLOW_STARTUP,
    SYNC_END,
    LED_ON,
    CONCENTRIC, 
    MIDI, 
    BACKGROUND_SHIMMER,
    STROBE,
    BREATH,
    BIOLUMINESCENCE,
    HEARTH, // append only, clients decode these by number
    DRIFT,
};


struct midiNoteTable {
  int velocity;
  int note;
  unsigned long long startTime;
  unsigned long long effectiveElapsed;
  bool sustainPressed;
  int instrument;
  uint8_t hue;        // carried per note from the animation message
  uint8_t saturation;
};
   
struct client_address {
  uint8_t address[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
  int id;
  float xPos;
  float yPos;
  float zPos;
  int32_t timerOffset;
  int delay;
  float distances[NUM_CLAPS];  
  activeStatus active = INACTIVE;
  float batteryPercentage;
  int tries;
  float distanceFromCenter;
  unsigned long lastUpdateTime;
  uint64_t timerQuerySendTime;
} ;

struct clap_table {
  unsigned long long clapTime;
  float xPos;
  float yPos;
};

struct message_address{
  uint8_t address[6];
  Version version;
  message_address() : address{0}, version(VERSION) {}
  message_address(const message_address& other) : version(other.version) {
    if (this != &other) memcpy(address, other.address, sizeof(address));
  }
};

struct message_midi_params { 
  int valMin;
  int valMax;
  int satMin;
  int satMax;
  int hue;
  int saturation; 
  int rangeMin;
  int rangeMax;
  float rmsMin;
  float rmsMax;
  int mode;
  int distance; // shimmer brightness falloff radius in m, 0 = the calibrated max distance
  bool distanceSwitch; // distance effects on the shimmer on/off
  uint8_t distanceEdge; // shimmer brightness at the falloff radius, % of the centre's. Sits in the bool's padding
  int distanceMode; // 0 = brightness attenuation, 1 = timing delay
  message_midi_params() : valMin(MIDI_VAL_MIN), valMax(MIDI_VAL_MAX), satMin(MIDI_SAT_MIN), satMax(MIDI_SAT_MAX), hue(0), saturation(255), rangeMin(MIDI_MIN_RANGE), rangeMax(MIDI_MAX_RANGE), rmsMin(-35.0f), rmsMax(-20.0f), mode(INPUT_MODE), distance(0), distanceSwitch(false), distanceEdge(50), distanceMode(0) {}
  message_midi_params(const message_midi_params& other) : valMin(other.valMin), valMax(other.valMax), satMin(other.satMin), satMax(other.satMax), hue(other.hue), saturation(other.saturation), rangeMin(other.rangeMin), rangeMax(other.rangeMax), rmsMin(other.rmsMin), rmsMax(other.rmsMax), mode(other.mode), distance(other.distance), distanceSwitch(other.distanceSwitch), distanceEdge(other.distanceEdge), distanceMode(other.distanceMode) {}

};

// already fills the 80-byte compat frame exactly, a new field has to fit in padding
static_assert(sizeof(message_midi_params) <= ESPNOW_CLIENT_COMPAT_SIZE - 24,
              "message_midi_params must fit the 80-byte client frame");

struct message_darkroom_params {
  int strobeMin;
  int strobeMax;
  int redlightMin;
  int redlightMax;
  int candlelightMin;
  int candlelightMax;
  bool redLightEnabled;
  bool candlelightEnabled;
  message_darkroom_params() : strobeMin(0), strobeMax(1023), redlightMin(0), redlightMax(1023), candlelightMin(0), candlelightMax(1023), redLightEnabled(false), candlelightEnabled(false) {}
  message_darkroom_params(const message_darkroom_params& other) : strobeMin(other.strobeMin), strobeMax(other.strobeMax), redlightMin(other.redlightMin), redlightMax(other.redlightMax), candlelightMin(other.candlelightMin), candlelightMax(other.candlelightMax), redLightEnabled(other.redLightEnabled), candlelightEnabled(other.candlelightEnabled) {}
};
struct animation_strobe {
  uint8_t frequency;
  unsigned long long startTime;
  int duration;
  int hue;
  int saturation;
  int brightness;
  animation_strobe() : frequency(0), startTime(0), duration(0), hue(0), saturation(0), brightness(0) {}
};

struct animation_blink {
  uint8_t repetitions;
  int duration;
  unsigned long long startTime;
  int hue;
  int saturation;
  int brightness;
  animation_blink() : repetitions(0), duration(0), startTime(0), hue(0), saturation(0), brightness(0) {}
};

struct animation_candle {
  unsigned long long startTime;
  int duration; 
  int hue;
  int saturation;
  int value;
  animation_candle() : startTime(0), duration(0), hue(0), saturation(0), value(0) {}
};

struct animation_sync_async_blink {
  int spreadTime;
  int blinkDuration;
  int pause;
  uint8_t repetitions;
  uint16_t animationReps;
  unsigned long long startTime;
  int hue;
  int saturation;
  int brightness;
  uint8_t fraction;
  animation_sync_async_blink() : spreadTime(0), blinkDuration(0), pause(0), repetitions(0), animationReps(0), startTime(0), hue(0), saturation(0), brightness(0), fraction(0) {}
};
struct animation_midi {
  uint8_t note;
  uint8_t velocity;
  uint8_t octaveDistance;
  uint8_t offset; // Offset to adjust the MIDI note to the correct LED position
  uint8_t instrument; // Optional field for instrument type
  uint8_t hue;        // FastLED 0-255, stamped by the raspi so clients never render a stale color
  uint8_t saturation; // 0-255
  animation_midi() : note(0), velocity(0), octaveDistance(0), offset(0), instrument(0), hue(18), saturation(102) {}
};

struct animation_background_shimmer {
  int hue;
  int saturation;
  int value;
  animation_background_shimmer() : hue(0), saturation(0), value(0) {}
};

// Candlelit windows: each one catches, burns for a while, gutters out, stays
// dark, catches again. Runs forever off a single broadcast — nothing is sent
// per frame, the board owns its own flame.
// The dark stretch is the effect and the battery saving at once: a window that
// is out draws nothing, and across a hundred of them the house stays lit
// regardless. Burn 90 s of every 120 and cap brightness at 70 of 255 and the
// LEDs draw about a fifth of what they would lit solid.
struct animation_hearth {
  uint16_t minBurnS;      // how long a window keeps burning
  uint16_t maxBurnS;
  uint16_t minDarkS;      // how long it stays out, i.e. the duty cycle
  uint16_t maxDarkS;
  uint16_t fadeInMs;      // catching
  uint16_t fadeOutMs;     // guttering
  uint8_t  hue;           // ~20 is candle orange
  uint8_t  hueVariance;   // per-window drift so no two windows match
  uint8_t  saturation;
  uint8_t  brightness;    // peak cap, the other half of the saving
  uint8_t  flarePercent;  // chance per frame of a gust
  animation_hearth() : minBurnS(60), maxBurnS(180), minDarkS(15), maxDarkS(50),
                       fadeInMs(1800), fadeOutMs(2500), hue(20), hueVariance(6),
                       saturation(230), brightness(70), flarePercent(3) {}
};

// The idle default, the shimmer with nobody singing: each lamp drifts up or down
// between two brightnesses at its own pace, deciding again at random every few
// seconds and easing round each turn, its colour following along a palette, and
// now and then rests dark. The rests take turns across the room by the synced clock, so never more
// than a quarter of the lamps are out at once. Runs off one broadcast; the master
// resends it now and then, which a lamp takes as new settings, not a restart.
#define DRIFT_PALETTES 10
struct animation_drift {
  uint16_t glowS;      // how long a lamp glows between rests, at least
  uint16_t restS;      // how long it rests dark, 0 never
  uint16_t lampCount;  // the master's board count, the rests are shared out over it
  uint8_t  minValue;   // the brightness each lamp wanders between
  uint8_t  maxValue;
  uint8_t  palette;    // 0 the shimmer's own, red to white
  uint8_t  speed;      // brightness steps a second a lamp drifts at
  uint8_t  turnMinS;   // seconds until it decides again which way, at random between the two
  uint8_t  turnMaxS;
  animation_drift() : glowS(60), restS(30), lampCount(0), minValue(20), maxValue(110), palette(0),
                      speed(5), turnMinS(4), turnMaxS(12) {}
};

struct animation_bioluminescence {
  uint32_t minInterval;  // ms between pulses (min)
  uint32_t maxInterval;  // ms between pulses (max)
  uint32_t fadeDuration; // ms for fade in + out total
  uint16_t repetitions;  // 0 = infinite
  uint8_t hue;
  uint8_t hueVariance;   // random ± hue shift per pulse
  uint8_t saturation;
  uint8_t brightness;
  animation_bioluminescence() : minInterval(2000), maxInterval(8000), fadeDuration(1500), repetitions(0), hue(140), hueVariance(20), saturation(220), brightness(80) {}
};

struct animation_breath {
  unsigned long long startTime; // master clock time the first cycle starts
  uint32_t cycleDuration;       // ms for one full in+out breath
  uint32_t spreadDelay;         // max phase offset across all lamps in ms
  uint16_t repetitions;         // 0 = infinite
  uint8_t hue;
  uint8_t saturation;
  uint8_t brightness;
  animation_breath() : startTime(0), cycleDuration(4000), spreadDelay(2000), repetitions(0), hue(96), saturation(180), brightness(200) {}
};

union animation_params {
  struct animation_strobe strobe;
  struct animation_midi midi;
  struct animation_blink blink;
  struct animation_sync_async_blink syncAsyncBlink;
  struct animation_background_shimmer backgroundShimmer;
  struct animation_candle candle;
  struct animation_breath breath;
  struct animation_bioluminescence bioluminescence;
  struct animation_hearth hearth;
  struct animation_drift drift;
  animation_params() {}
  ~animation_params() {}
};


struct message_animation {
  animationEnum animationType;
  animation_params animationParams;
  unsigned long timeStamp;
  message_animation() : animationType(OFF), animationParams(), timeStamp(0) {}
};

struct message_got_timer{
  int delayAverage;
  float batteryPercentage;
  long long perceivedTime;
  long long offset;
  unsigned long long sendTime;
  message_got_timer() : delayAverage(0), batteryPercentage(0.0), perceivedTime(0), offset(0), sendTime(0) {}
};

struct message_status {
  float batteryPercentage;
  message_status() : batteryPercentage(0.0) {}
};

struct message_ask_command {
  float batteryPercentage;
  unsigned long long perceivedTime;
  message_ask_command() : batteryPercentage(0.0), perceivedTime(0) {}
};


struct message_system_status {
  int numDevices;
  message_system_status() :  numDevices(0) {}
};

struct message_sleep_wakeup {
  unsigned long long duration; 
  message_sleep_wakeup() : duration(0) {}

};
struct message_timer {
  uint16_t counter;
  uint64_t sendTime;
  uint64_t receiveTime;
  uint16_t lastDelay;
  bool reset;
  int addressId;
  message_timer() :  counter(0), sendTime(0), receiveTime(0), lastDelay(0), reset(false), addressId(0) {}
} ;

// Raw ADC statistics from the microphone, enough to tell a dead mic from a
// working one that simply had nothing to hear.
struct message_mic_test {
  uint16_t minLevel;   // raw counts, 0-4095
  uint16_t maxLevel;
  uint16_t meanLevel;  // sits near mid-rail on a healthy bias network
  uint16_t rms;        // deviation about the mean — the actual signal
  uint16_t samples;
  message_mic_test() : minLevel(0), maxLevel(0), meanLevel(0), rms(0), samples(0) {}
};

// What one client knows about itself. Sent only when asked, one board at a
// time, so a fleet check is a list of boards that answered and boards that
// didn't — silence is the interesting half of the reading.
// An OTA is the one time a client leaves ESP-NOW for a real AP, so it has to be
// told which one — the pi is on WLIAN at home and its own Sparkles hotspot when
// that is out of range, and the firmware it fetches lives on the pi either way.
// Compiling the network in meant a board hunting for an SSID that was not up.
// Too big for the 80-byte compat frame, so this one goes out full size; it fits
// inside message_log, so sizeof(message_data) does not move.
struct message_ota_request {
  char ssid[33];      // 32 + NUL, the 802.11 maximum
  char password[64];  // 63 + NUL, the WPA2 maximum
  char url[80];
  message_ota_request() { ssid[0] = '\0'; password[0] = '\0'; url[0] = '\0'; }
};

struct message_health {
  float    batteryPercentage;
  uint32_t freeHeap;
  uint32_t minFreeHeap;   // low water mark since boot, catches a slow leak
  uint32_t uptimeS;       // short uptime after a long run means it rebooted
  int32_t  addressId;
  int8_t   rssi;          // stamped by the master from the frame that carried this
  uint8_t  resetReason;   // esp_reset_reason() of the last boot
  char     version[8];
  message_health() : batteryPercentage(0.0f), freeHeap(0), minFreeHeap(0), uptimeS(0),
                     addressId(-1), rssi(0), resetReason(0) { version[0] = '\0'; }
};

// the reply has to survive the 80-byte compat frame every client sends in
static_assert(sizeof(message_health) <= ESPNOW_CLIENT_COMPAT_SIZE - 24,
              "message_health must fit the 80-byte client frame");


struct message_clap {
  unsigned long long clapTime;
  bool clapHappened;
  uint8_t chirpIndex; // which chirp of the burst this belongs to, emitter and client agree on it
  message_clap() : clapTime(0), clapHappened(true), chirpIndex(0) {}
};
struct message_config_data {
  int boardId;
  float xPos;
  float yPos;
  float distance;
  float minDistance;
  float maxDistance;
  float minX;
  float minY;
  float maxX;
  float maxY;
  float soundSpeed; // m/s the distance was measured with, so the delay effect turns it back into the same time

  message_config_data() : boardId(0), xPos(0.0), yPos(0.0), distance(0.0), minDistance(0.0), maxDistance(0.0), minX(0.0), minY(0.0), maxX(0.0), maxY(0.0), soundSpeed(0.0) {}
};

// config goes out in the 80-byte compat frame like everything else the master sends
static_assert(sizeof(message_config_data) <= ESPNOW_CLIENT_COMPAT_SIZE - 24,
              "message_config_data must fit the 80-byte client frame");

struct message_update_version {
  Version version;
  char otaUrl[55];  // fits within 80-byte compat frame (59-byte payload - 4 byte Version)
  message_update_version() : version(VERSION) { otaUrl[0] = '\0'; }
  message_update_version(const message_update_version& other) : version(other.version) {
    memcpy(otaUrl, other.otaUrl, sizeof(otaUrl));
  }
};

struct message_command {
  uint8_t commandType;
  float param = 0.0f;
  message_command() : commandType(0), param(0.0f) {}
  message_command(uint8_t cmdType) : commandType(cmdType), param(0.0f) {}
  message_command(uint8_t cmdType, float p) : commandType(cmdType), param(p) {}
  message_command(const message_command& other) : commandType(other.commandType), param(other.param) {}
};


struct message_log {
  char text[180];
};

// message_log is what currently sets the size of the payload union. Staying
// inside it keeps sizeof(message_data) — and so every frame already in flight —
// exactly as it was.
static_assert(sizeof(message_ota_request) <= sizeof(message_log),
              "message_ota_request must not grow the payload union");

struct message_timer_response {
  int64_t estimatedMasterTime;
  int     addressId;
  message_timer_response() : estimatedMasterTime(0), addressId(-1) {}
};

union message_payload {
  struct message_address        address;
  struct message_timer          timer;
  struct message_animation      animation;
  struct message_got_timer      gotTimer;
  struct message_status         status;
  struct message_system_status  systemStatus;
  struct message_ask_command    askCommand;
  struct message_sleep_wakeup   sleepWakeup;
  struct message_clap           clap;
  struct message_mic_test       micTest;
  struct message_health         health;
  struct message_ota_request    otaRequest;
  struct message_config_data    configData;
  struct message_update_version updateVersion;
  struct message_command        command;
  struct message_midi_params    midiParams;
  struct message_darkroom_params  darkroomParams;
  struct message_log              log;
  struct message_timer_response  timerResponse;
  message_payload() {}
  message_payload(const message_payload& other) {
      if (this != &other) memcpy(this, &other, sizeof(message_payload));
  }
  message_payload& operator=(const message_payload& other) {
      if (this != &other)
          memcpy(this, &other, sizeof(message_payload));
      return *this;
  }
  ~message_payload() {
  }
};

// esp_now_send refuses anything larger, and MSG_LOG/MSG_OTA_REQUEST both go out
// at full size — so this is the ceiling the payload union has to live under
static_assert(sizeof(message_payload) + 24 <= 250,
              "message_data must fit an ESP-NOW frame");

struct message_data {
  uint8_t         messageType;
  uint8_t         targetAddress[6];
  uint8_t         senderAddress[6];
  uint64_t         msgReceiveTime;
  message_payload payload;
  message_data()
      : messageType(0), targetAddress{0}, senderAddress{0}, msgReceiveTime(0), payload() {}
  message_data(const message_data& other) {
      if (this != &other) {
          messageType = other.messageType;
          memcpy(this->targetAddress, other.targetAddress, sizeof(this->targetAddress));
          memcpy(this->senderAddress, other.senderAddress, sizeof(this->senderAddress));
          msgReceiveTime = other.msgReceiveTime;
          payload = other.payload;
      }
  }
  
  message_data& operator=(const message_data& other) {
      if (this != &other) {
          messageType = other.messageType;
          memcpy(this->targetAddress, other.targetAddress, sizeof(this->targetAddress));
          memcpy(this->senderAddress, other.senderAddress, sizeof(this->senderAddress));
          payload = other.payload;
      }
      return *this;
  }
};




#endif