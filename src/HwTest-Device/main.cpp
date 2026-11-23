#include <Arduino.h>
#include <MyDefines.h>
#include "soc/rtc.h"
#include "esp_mac.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include <algorithm>

// The factory test. hw_test.py sends one command per line and every answer
// starts with the command's name; the judging is all done on the mac.

#define MIC_RATE 10000          // same as the chirp recorder
#define MIC_MAX_MS 2000
#define XTAL_START_MS 2000      // a crystal that has not started by then is dead
#define XTAL_CAL_CYCLES 2000    // about 61 ms of the 32k crystal per reading
#define XTAL_MAX_READINGS 64

const int ledPins[6] = {LEDPINRED1, LEDPINGREEN1, LEDPINBLUE1, LEDPINRED2, LEDPINGREEN2, LEDPINBLUE2};

uint16_t micBuf[MIC_RATE * MIC_MAX_MS / 1000];
uint32_t xtalCal[XTAL_MAX_READINGS];
String line;
int blinkDuty[6];
bool blinking = false;
bool blinkOn = false;
unsigned long lastBlink = 0;

static const char* resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "POWERON";
    case ESP_RST_EXT:       return "EXT";
    case ESP_RST_SW:        return "SW";
    case ESP_RST_PANIC:     return "PANIC";
    case ESP_RST_INT_WDT:   return "INT_WDT";
    case ESP_RST_TASK_WDT:  return "TASK_WDT";
    case ESP_RST_WDT:       return "WDT";
    case ESP_RST_DEEPSLEEP: return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:  return "BROWNOUT";
    default:                return "UNKNOWN";
  }
}

float measureBatteryVoltage() {
  analogReadResolution(12);
  analogSetPinAttenuation(BATTERY_PIN, ADC_11db);
  for (int i = 0; i < 4; i++) analogRead(BATTERY_PIN);  // let the input settle
  const int n = 64;
  int samples[n];
  for (int i = 0; i < n; i++) {
    samples[i] = analogRead(BATTERY_PIN);
    delay(1);
  }
  std::sort(samples, samples + n);
  long sum = 0;
  for (int i = n / 4; i < n * 3 / 4; i++) sum += samples[i];
  return sum / (float)(n / 2) * BATTERY_VOLTS_PER_COUNT;
}

void setLeds(const int* duty) {
  for (int i = 0; i < 6; i++) ledcWrite(ledPins[i], duty[i]);
}

void reportInfo() {
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  esp_chip_info_t chip;
  esp_chip_info(&chip);
  uint32_t flashSize = 0;
  esp_flash_get_size(NULL, &flashSize);
  Serial.printf("info fw=hwtest mac=%02x:%02x:%02x:%02x:%02x:%02x rev=%d.%d flash=%u psram=%u battery=%.2f reset=%s\n",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], chip.revision / 100, chip.revision % 100,
                flashSize, ESP.getPsramSize(), measureBatteryVoltage(), resetReasonName(esp_reset_reason()));
}

// raw ADC samples of the mic at MIC_RATE, three hex digits each, 100 to a line
void recordMic(int ms) {
  int n = constrain(ms, 10, MIC_MAX_MS) * (MIC_RATE / 1000);
  pinMode(AUDIO_PIN, INPUT);
  analogRead(AUDIO_PIN);
  const int64_t interval = 1000000 / MIC_RATE;
  int64_t first = esp_timer_get_time();
  int64_t next = first, last = first;
  for (int i = 0; i < n; i++) {
    while (esp_timer_get_time() < next) {}
    last = esp_timer_get_time();
    micBuf[i] = analogRead(AUDIO_PIN);
    next += interval;
  }
  // the span of n - 1 sample gaps, so the mac knows the real rate if analogRead overran
  Serial.printf("mic n=%d us=%lld\n", n, last - first);
  char hex[3 * 100 + 1];
  for (int i = 0; i < n; i += 100) {
    int k = 0;
    for (int j = i; j < n && j < i + 100; j++) k += sprintf(hex + k, "%03x", micBuf[j] & 0xfff);
    Serial.println(hex);
  }
  Serial.println("mic end");
}

// Starts the 32k crystal and times it against the 40 MHz one for a while. Each
// reading is rtc_clk_cal's slow clock period in us, Q13.19, 0 when it stalled.
void measureXtal(int ms) {
  rtc_clk_32k_enable(true);
  unsigned long start = millis();
  long startup = -1;
  while (millis() - start < XTAL_START_MS) {
    if (rtc_clk_cal(RTC_CAL_32K_XTAL, 100) != 0) {
      startup = millis() - start;
      break;
    }
  }
  int count = 0;
  if (startup >= 0) {
    delay(250);  // let the amplitude build before judging the frequency
    unsigned long begin = millis();
    while (count < XTAL_MAX_READINGS && millis() - begin < (unsigned long)ms) {
      xtalCal[count++] = rtc_clk_cal(RTC_CAL_32K_XTAL, XTAL_CAL_CYCLES);
    }
  }
  rtc_clk_32k_enable(false);
  Serial.printf("xtal startup=%ld cal=", startup);
  for (int i = 0; i < count; i++) Serial.printf(i ? ",%u" : "%u", xtalCal[i]);
  Serial.println();
}

void handleLine(String cmd) {
  cmd.trim();
  if (cmd == "info") {
    reportInfo();
  } else if (cmd.startsWith("led ")) {
    int duty[6] = {0};
    sscanf(cmd.c_str() + 4, "%d %d %d %d %d %d", &duty[0], &duty[1], &duty[2], &duty[3], &duty[4], &duty[5]);
    blinking = false;
    setLeds(duty);
    Serial.println("led ok");
  } else if (cmd.startsWith("blink ")) {
    memset(blinkDuty, 0, sizeof(blinkDuty));
    sscanf(cmd.c_str() + 6, "%d %d %d %d %d %d", &blinkDuty[0], &blinkDuty[1], &blinkDuty[2], &blinkDuty[3], &blinkDuty[4], &blinkDuty[5]);
    blinking = true;
    Serial.println("blink ok");
  } else if (cmd.startsWith("mic ")) {
    recordMic(cmd.substring(4).toInt());
  } else if (cmd.startsWith("xtal ")) {
    measureXtal(cmd.substring(5).toInt());
  } else if (cmd.length()) {
    Serial.printf("error unknown command %s\n", cmd.c_str());
  }
}

void setup() {
  Serial.begin(115200);
  for (int i = 0; i < 6; i++) ledcAttach(ledPins[i], LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
  int off[6] = {0};
  setLeds(off);
  Serial.println("hwtest ready");
}

void loop() {
  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\n') {
      handleLine(line);
      line = "";
    } else if (c != '\r' && line.length() < 100) {
      line += c;
    }
  }
  if (blinking && millis() - lastBlink >= 500) {
    lastBlink = millis();
    blinkOn = !blinkOn;
    int off[6] = {0};
    setLeds(blinkOn ? blinkDuty : off);
  }
  delay(1);
}
