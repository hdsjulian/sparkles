#include <Arduino.h>
#include <MyDefines.h>
#include <esp_log.h>
#include "esp_now.h"
#include <LittleFS.h>
#include "WiFi.h"
#include <LedHandler.h>
#include <MessageHandler.h>
#include <Version.h>
#include <ArduinoJson.h>
#include "esp_sleep.h"
#include "esp_system.h"
#include "soc/rtc.h"
#include <Preferences.h>

LedHandler& ledInstance = LedHandler::getInstance();
MessageHandler& msgHandler = MessageHandler::getInstance();
static Preferences prefs; // clock checkpoint + sleep schedule, survives reboots without the pi
uint8_t myAddress[6];
bool g_loggingEnabled = false;

static const char* animationTypeName(animationEnum type) {
    switch (type) {
        case OFF:                return "off";
        case FLASH:              return "flash";
        case BLINK:              return "blink";
        case BATTERY_BLINK:      return "battery_blink";
        case CANDLE:             return "candle";
        case SYNC_ASYNC_BLINK:   return "sync_async_blink";
        case SYNC_BLINK:         return "sync_blink";
        case SLOW_STARTUP:       return "slow_startup";
        case SYNC_END:           return "sync_end";
        case LED_ON:             return "led_on";
        case CONCENTRIC:         return "concentric";
        case MIDI:               return "midi";
        case BACKGROUND_SHIMMER: return "background_shimmer";
        case STROBE:             return "strobe";
        case BREATH:             return "breath";
        case BIOLUMINESCENCE:    return "bioluminescence";
        case HEARTH:             return "hearth";
        case DRIFT:              return "drift";
        default:                 return "unknown";
    }
}

MessageHandler& getMessageHandlerInstance() { return msgHandler; }

bool lfs_started = true;

void OnDataRecv(const esp_now_recv_info *mac, const uint8_t *incomingData, int len) {
}

void OnDataSent(const uint8_t *mac_addr, esp_now_send_status_t sendStatus) {
}

unsigned long lastTick = 0;

#define SLEEP_BROADCAST_INTERVAL_MS 1000
#define SLEEP_BROADCAST_DURATION_MS (5 * 60 * 1000)  // 5 minutes in ms
#define MIDI_IDLE_ANIMATION_MS (5 * 60 * 1000)  // 5 minutes of no singing or MIDI before the animation comes back
#define HEADBAND_IDLE_MS 3000   // the headband's frames stopped without a headband_done; past MUSIC_HOLD_MS

#ifdef EMERGENCY_BREATH
// emergency-master: no pi. The breath runs in waves on its own, in the candle's
// colour, from the address list the master keeps, and comes back by itself after
// every night's sleep. The values are build flags of the emergency-master env.
#ifndef EMERGENCY_CYCLE_MS
#define EMERGENCY_CYCLE_MS 1500
#endif
#ifndef EMERGENCY_SPREAD_MS
#define EMERGENCY_SPREAD_MS 4000
#endif
#ifndef EMERGENCY_WAVE_EVERY_MS
#define EMERGENCY_WAVE_EVERY_MS 6000
#endif
#ifndef EMERGENCY_BRIGHTNESS
#define EMERGENCY_BRIGHTNESS 120
#endif
#define EMERGENCY_HUE 20          // the candle's
#define EMERGENCY_SATURATION 210
// the boot's wake runs at least 11 min, two of the lamps' naps; the breath
// doesn't wait that out, a lamp that turns up later falls into step once synced
#define EMERGENCY_FIRST_START_MS (3UL * 60UL * 1000UL)

static void startEmergencyBreath() {
    message_animation anim;
    anim.animationType = BREATH;
    anim.animationParams.breath.cycleDuration = EMERGENCY_CYCLE_MS;
    anim.animationParams.breath.spreadDelay   = EMERGENCY_SPREAD_MS;
    anim.animationParams.breath.repetitions   = 0;
    anim.animationParams.breath.hue           = EMERGENCY_HUE;
    anim.animationParams.breath.saturation    = EMERGENCY_SATURATION;
    anim.animationParams.breath.brightness    = EMERGENCY_BRIGHTNESS;
    msgHandler.sendBreath(anim, EMERGENCY_WAVE_EVERY_MS);
}
#endif

// The command that started the last breath, hearth, bioluminescence, candle or darkroom,
// started again by that idle timeout: singing, MIDI and the headband each take
// the lamps over and leave them dark. Empty: the drift, or nothing after a Stop.
static char lastAmbientCmd[512] = "";
// The headband's frames take the lamps like music, but only while they come: the
// time of its last one, matched against lastMidiTime to tell it from singing, and
// whether it was the waiting glow of a headband nobody wears.
static unsigned long long headbandAt = 0;
static bool headbandWaiting = false;

// the website's own animations, which go ahead of that waiting glow
static bool isLampCommand(const char* cmd) {
    static const char* const cmds[] = {"breath", "hearth", "bioluminescence", "candle_all",
        "set_darkroom_params", "drift", "animate_toggle", "blink", "blink_all",
        "blink_battery_all", "strobe_all"};
    for (const char* c : cmds) if (strcmp(cmd, c) == 0) return true;
    return false;
}

static TaskHandle_t sleepBroadcastTaskHandle = NULL;
static TaskHandle_t sleepTestTaskHandle = NULL;
static volatile bool sleepTestCancel = false;
static TaskHandle_t sleepUntilTaskHandle = NULL;
static volatile bool sleepUntilCancel = false;
// true once the wake sequence has started (cancelled or the target time was
// reached) but before the tail-end sentinel broadcast finishes — the UI
// should stop showing "sleeping" here, not 11 minutes later when the task
// object itself finally frees
static volatile bool sleepUntilWaking = false;
// aborts a verified wake early — asking for sleep while one is running must win,
// otherwise the wake keeps shouting the morning sentinel over the sleep broadcast
static volatile bool wakeCancel = false;
static volatile int sleepUntilReturned = 0;  // clients back so far during the verified wake
static volatile int sleepUntilExpected = 0;  // clients expected back (persisted list size)
static TaskHandle_t wakeNowTaskHandle = NULL;
// set by wake_now to stop the recurring scheduled sleep phase and keep loop()
// from restarting it; auto-clears at the next natural wake (out of sleep window)
static volatile bool sleepScheduleOverride = false;
// persistent "fully manual" mode: the recurring sleep/wake schedule is ignored
// entirely; sleep/wake happen only on explicit Sleep Now / Wake Now. Survives reboot.
static volatile bool manualMode = false;
static void serialSendDoc(JsonDocument& doc);
static void runVerifiedWake(bool wasCancelled);
// the core 1 writer every line for the pi goes through (MessageHandler_master.cpp)
void serialStart();
void serialSend(JsonDocument& doc);
uint32_t serialDroppedLines();

// One-shot "sleep right now until HH:MM" — for the pack-up/power-cycle workflow:
// set the fleet up, then either work on it live or force it dark until showtime,
// independent of (and without touching) the recurring daily sleep/wakeup schedule.
// wrapped (if given) reports whether the target had already passed today —
// correct to roll to tomorrow for a fresh command, wrong when resuming one
// that was interrupted by a power cycle (see the suActive resume in setup())
static long secondsUntilTimeOfDay(int targetH, int targetM, int targetS, bool* wrapped = nullptr) {
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    time_t now = tv.tv_sec;
    struct tm *ct = localtime(&now);
    long nowSeconds = ct->tm_hour * 3600L + ct->tm_min * 60L + ct->tm_sec;
    long targetSeconds = (long)targetH * 3600L + (long)targetM * 60L + (long)targetS;
    long diff = targetSeconds - nowSeconds;
    bool didWrap = diff <= 0;
    if (didWrap) diff += 24L * 3600L; // already passed today -> tomorrow
    if (wrapped) *wrapped = didWrap;
    return diff;
}

static void sleepUntilTask(void* pvParameters) {
    int* target = (int*)pvParameters;
    int targetH = target[0], targetM = target[1], targetS = target[2];
    bool skipResync = target[3] != 0;
    bool indefinite = target[4] != 0;  // "sleep_now": hold until cancelled, no wake time
    delete[] target;

    long totalSeconds = indefinite ? 0 : secondsUntilTimeOfDay(targetH, targetM, targetS);
    prefs.putInt("suH", targetH);
    prefs.putInt("suM", targetM);
    prefs.putInt("suS", targetS);
    prefs.putBool("suActive", true);
    prefs.putBool("suIndef", indefinite);
    {
        JsonDocument r; r["event"] = "sleep_until_start";
        r["targetHours"] = targetH; r["targetMinutes"] = targetM; r["targetSeconds"] = targetS;
        r["duration_s"] = totalSeconds; r["indefinite"] = indefinite;
        serialSendDoc(r);
    }

    // "Wake Up At" / "sleep now" / boot-resume: the fleet is already asleep (or we
    // just want everyone down definitively), so an opening resync is pointless
    // (unicasts miss sleeping radios) and harmful (marks sleepers falsely active,
    // and with many clients can stall long enough that sleep never starts). Skip it.
    if (!skipResync && !indefinite) {
        msgHandler.startFastResyncTask();
        while (msgHandler.isFastResyncRunning()) {
            vTaskDelay(pdMS_TO_TICKS(100));
        }
        vTaskDelay(pdMS_TO_TICKS(3000)); // clients still blink/settle after a resync — give them 3s before the first sleep broadcast
    }

    // Stop the idle animation loop before broadcasting sleep. Otherwise the master
    // sends animations AND sleep at once (the resync path above even restarts the
    // loop), and a napping client can catch an animation instead of the sleep ping
    // and stay awake -> "some lights don't sleep". Also tells clients to go dark now.
    msgHandler.stopAllAnimations();

    unsigned long long durationMicros = (unsigned long long)SLEEP_BROADCAST_DURATION_MS * 1000ULL;
    unsigned long phaseStart = millis();
    unsigned long phaseDurationMs = (unsigned long)totalSeconds * 1000UL;
    // indefinite: broadcast sleep at 1 Hz forever until cancelled (Wake Up Now)
    while (!sleepUntilCancel && (indefinite || millis() - phaseStart < phaseDurationMs)) {
        msgHandler.sendSleepWakeupMessage(durationMicros);
        vTaskDelay(pdMS_TO_TICKS(SLEEP_BROADCAST_INTERVAL_MS));
    }
    bool wasCancelled = sleepUntilCancel;
    sleepUntilCancel = false;
    prefs.putBool("suActive", false);
    prefs.putBool("suIndef", false);

    runVerifiedWake(wasCancelled);

    sleepUntilTaskHandle = NULL;
    vTaskDelete(NULL);
}

// Broadcast the wake sentinel until every known client has actually re-announced
// and resynced (marked active), not just for a fixed window. Shared by the
// sleep-hold cancel/expiry and the standalone "wake now". A napping client hears
// the sentinel at its next listen window (<=1 nap), self-announces, and the
// master resyncs it. Keeps going until all are back, or a 20 min cap for genuine
// stragglers (min 2 nap cycles first). Empty list -> fixed window, accept whoever
// announces. Then resumes the animation loop so the fleet has traffic to stay up.
static void runVerifiedWake(bool wasCancelled) {
    sleepUntilWaking = true;
    int total = 0;
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(msgHandler.getItemFromAddressList(i).address,
                   MessageHandler::emptyAddress, 6) == 0) break;
        total++;
    }
    sleepUntilExpected = total;
    sleepUntilReturned = 0;
    msgHandler.setAddressListInactive();
    {
        JsonDocument r; r["event"] = "sleep_until_done"; r["cancelled"] = wasCancelled;
        r["expected"] = total;
        serialSendDoc(r);
    }

    unsigned long wakeStart = millis();
    const unsigned long WAKE_MAX_MS = 20UL * 60UL * 1000UL;
    const unsigned long WAKE_MIN_MS = 2UL * SLEEP_BROADCAST_DURATION_MS + 60000UL; // >=2 nap cycles
    const unsigned long WAKE_STALL_MS = 5UL * 60UL * 1000UL; // no arrivals for this long = done
    int returned = -1;
    unsigned long lastArrival = millis();
    // Once, up front. A board that was already awake never announces on its own
    // — the morning sentinel means nothing to one that never napped — so without
    // this the count sits at 0 of N for the full twenty minutes. Clients keep
    // announcing until the master acknowledges them, so one prompt is enough,
    // and repeating it restarts every client's announce in the middle of being
    // synced. Sleeping boards still arrive on their own via the sentinel.
    msgHandler.broadcastReannounce();

    while (!wakeCancel && millis() - wakeStart < WAKE_MAX_MS) {
        msgHandler.sendSleepWakeupMessage(0);
        int active = msgHandler.getNumDevices();
        if (active != returned) {
            returned = active;
            lastArrival = millis();
            sleepUntilReturned = active;
            // The list was empty when the wake started (a reset, say), so there
            // is no target to count towards — report what has actually turned up
            // rather than "6/0".
            if (total == 0) sleepUntilExpected = active;
            JsonDocument r; r["event"] = "sleep_until_wake_progress";
            r["returned"] = returned; r["expected"] = total;
            r["elapsed_s"] = (long)((millis() - wakeStart) / 1000);
            serialSendDoc(r);
        }
        if (total > 0 && returned >= total && millis() - wakeStart >= WAKE_MIN_MS) break;
        // Nothing was expected, so the two-nap minimum has nothing to protect:
        // stop once boards have stopped arriving instead of sitting out 11 min.
        if (total == 0 && millis() - lastArrival > 60000UL && millis() - wakeStart >= 60000UL) break;
        // Stalled: whoever is left is not coming. Better to hand the fleet back
        // than to keep broadcasting at it for the rest of the twenty minutes.
        if (millis() - lastArrival > WAKE_STALL_MS && millis() - wakeStart >= WAKE_MIN_MS) {
            ESP_LOGW("MSG", "Wake stalled at %d of %d, giving up", returned, total);
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }

    msgHandler.resumeAnimationLoop();
    {
        JsonDocument r; r["event"] = "sleep_until_wake_done";
        r["returned"] = (returned < 0) ? 0 : returned; r["expected"] = total;
        JsonArray missing = r["missing_ids"].to<JsonArray>();
        for (int i = 0; i < NUM_DEVICES; i++) {
            if (memcmp(msgHandler.getItemFromAddressList(i).address,
                       MessageHandler::emptyAddress, 6) == 0) break;
            if (msgHandler.getActiveStatus(i) != ACTIVE) missing.add(i);
        }
        r["success"] = (total > 0 && returned >= total);
        serialSendDoc(r);
    }
    wakeCancel = false;
    sleepUntilWaking = false;
}

// "Wake Now" with no sleep-hold task running (e.g. fleet asleep via fail-closed).
static void wakeNowTask(void* pvParameters) {
    runVerifiedWake(true);
    wakeNowTaskHandle = NULL;
    vTaskDelete(NULL);
}

// Cancel all sleep activity and wake the whole fleet (verified). Shared by
// wake_now and by entering manual mode.
static void triggerWakeAll() {
    sleepScheduleOverride = true;             // stop + suppress the recurring phase
    if (sleepUntilTaskHandle != NULL) {
        sleepUntilCancel = true;              // hold task runs the verified wake
    } else if (sleepBroadcastTaskHandle == NULL && wakeNowTaskHandle == NULL && !sleepUntilWaking) {
        xTaskCreatePinnedToCore(wakeNowTask, "wakeNow", 8192, NULL, 1, &wakeNowTaskHandle, 1);
    }
}

static void sleepBroadcastTask(void* pvParameters) {
    unsigned long long durationMicros = (unsigned long long)SLEEP_BROADCAST_DURATION_MS * 1000ULL;

    {
        JsonDocument r; r["event"] = "sleep_phase"; r["status"] = "start";
        serialSendDoc(r);
    }

    // Same shape as sleep_now and sleep_until: no opening resync. Aligning
    // timers on the way down buys nothing — a night of clock drift undoes it,
    // and the resync that matters happens on the way back up, when every board
    // announces itself and the master syncs it then. A sweep here only delays
    // the sleep and spends minutes of unicast on boards about to go dark.
    // Animations off first, so a napping client's listen window catches the
    // sleep ping rather than an animation, which it would read as morning.
    msgHandler.stopAllAnimations();

    // stop broadcasting if Wake Now was pressed (sleepScheduleOverride) or manual
    // mode was enabled mid-phase (manualMode) — then the wake sequence below runs
    while (msgHandler.isInSleepPhase() && !sleepScheduleOverride && !manualMode) {
        msgHandler.sendSleepWakeupMessage(durationMicros);
        vTaskDelay(pdMS_TO_TICKS(SLEEP_BROADCAST_INTERVAL_MS));
    }
    // Wake Now or manual mode ending the phase is a cancel, same as the manual paths
    bool wasCancelled = sleepScheduleOverride || manualMode;
    {
        JsonDocument r; r["event"] = "sleep_phase"; r["status"] = "end";
        serialSendDoc(r);
    }
    // Exactly the wake the manual paths use: mark everyone inactive, shout the
    // morning sentinel until every board has actually announced and resynced
    // rather than for a fixed window and hope, then restart the animation loop.
    runVerifiedWake(wasCancelled);
    sleepBroadcastTaskHandle = NULL;
    vTaskDelete(NULL);
}

// ── Serial bridge ─────────────────────────────────────────────────────────────

// fixed-size line buffer, no String churn on the hot path (same as Music-Device had);
// big enough for dist_cal_boards with every board in it
static char serialLineBuffer[1024];
static size_t serialLineLen = 0;

static void serialSendDoc(JsonDocument& doc) {
    serialSend(doc);
}

// Full address-list dump, shared by get_address_list and anything that mutates
// the list (remove_device/remove_all_devices) — the UI clears its local device
// map and rebuilds strictly from this, so removed/shifted boards never linger.
static void emitAddressList() {
    for (int i = 0; i < NUM_DEVICES; i++) {
        client_address a = msgHandler.getItemFromAddressList(i);
        if (memcmp(a.address, MessageHandler::emptyAddress, 6) == 0) break;
        JsonDocument r;
        r["event"] = "update_board";
        r["id"]    = i;
        char mac[18];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
            a.address[0], a.address[1], a.address[2],
            a.address[3], a.address[4], a.address[5]);
        r["address"]           = mac;
        r["status"]            = (a.active == ACTIVE) ? "active" : "inactive";
        r["batteryPercentage"] = a.batteryPercentage;
        r["distance"]          = a.distanceFromCenter;
        r["xpos"]              = a.xPos;
        r["ypos"]              = a.yPos;
        r["lastUpdateTime"]    = (unsigned long)a.lastUpdateTime;
        r["timerOffset"]       = (long)a.timerOffset;
        r["delay"]             = a.delay;
        serialSendDoc(r);
    }
    JsonDocument summary;
    summary["event"]      = "address_list";
    summary["numDevices"] = msgHandler.getNumDevices();
    serialSendDoc(summary);
}

static void handleSerialCommand(const char* line);

// The music is over: the last ambient again, or the idle loop and with it the drift
static void resumeAfterMusic(const char* why) {
    msgHandler.setLastMidiTime(0);
    headbandAt = 0;
    if (lastAmbientCmd[0]) {
        LOG_I("MSG", "%s, starting the last animation again", why);
        char line[sizeof(lastAmbientCmd)];
        strlcpy(line, lastAmbientCmd, sizeof(line));   // the command stores itself again
        handleSerialCommand(line);
        JsonDocument r;   // so the pi's log shows it happened
        r["event"] = "idle_restart";
        r["line"]  = line;
        serialSendDoc(r);
    } else {
        ESP_LOGI("MSG", "%s, resuming the idle animation", why);
        msgHandler.resumeAnimationLoop();
    }
}

static void handleSerialCommand(const char* line) {
    JsonDocument doc;
    DeserializationError err = deserializeJson(doc, line);
    if (err) return;

    const char* cmd = doc["cmd"] | "";

    // kept in prefs too, a reboot shouldn't bring back the idle loop instead
    if ((strcmp(cmd, "breath") == 0 || strcmp(cmd, "hearth") == 0 || strcmp(cmd, "bioluminescence") == 0 ||
         strcmp(cmd, "candle_all") == 0 || strcmp(cmd, "set_darkroom_params") == 0) && (doc["boardId"] | -1) < 0) {
        if (strcmp(lastAmbientCmd, line) != 0) {
            strlcpy(lastAmbientCmd, line, sizeof(lastAmbientCmd));
            prefs.putString("ambient", lastAmbientCmd);
        }
    } else if (strcmp(cmd, "animation_off") == 0 || strcmp(cmd, "animate_toggle") == 0 || strcmp(cmd, "drift") == 0) {
        if (lastAmbientCmd[0]) {
            lastAmbientCmd[0] = '\0';
            prefs.remove("ambient");
        }
    }

    // the pi holds the waiting glow back for these, and its frames stop counting
    // as music, or handleSend would drop the animation for them
    if (headbandWaiting && headbandAt != 0 && msgHandler.getLastMidiTime() == headbandAt && isLampCommand(cmd)) {
        msgHandler.setLastMidiTime(0);
        headbandAt = 0;
    }

    if (strcmp(cmd, "set_log_level") == 0) {
        int level = doc["level"] | 0;
        esp_log_level_set("*", (esp_log_level_t)level);
        JsonDocument r; r["event"] = "log_level"; r["level"] = level;
        serialSendDoc(r);

    } else if (strcmp(cmd, "animate_toggle") == 0) {
        bool running = msgHandler.isAnimationLoopRunning();
        if (running) {
            msgHandler.setAnimationLoopEnabled(false); // stays off until asked for again
            msgHandler.stopAllAnimations();
        } else {
            msgHandler.startDrift();
        }
        JsonDocument r;
        r["event"] = "animate_status";
        r["status"] = !running;
        r["animation"] = animationTypeName(msgHandler.getLastAnimationType());
        serialSendDoc(r);

    } else if (strcmp(cmd, "animation_off") == 0) {
        msgHandler.setAnimationLoopEnabled(false); // stays off until asked for again
        msgHandler.stopAllAnimations();

    } else if (strcmp(cmd, "get_animate_status") == 0) {
        JsonDocument r;
        r["event"]  = "animate_status";
        r["status"] = msgHandler.isAnimationLoopRunning();
        r["animation"] = animationTypeName(msgHandler.getLastAnimationType());
        serialSendDoc(r);

    } else if (strcmp(cmd, "blink") == 0) {
        message_animation a{};
        a.animationType = BLINK;
        a.animationParams.blink.brightness  = 255;
        a.animationParams.blink.duration    = 500;
        a.animationParams.blink.repetitions = 3;
        a.animationParams.blink.startTime   = esp_timer_get_time() + 100000;
        msgHandler.sendAnimation(a, doc["boardId"].as<int>());

    } else if (strcmp(cmd, "blink_all") == 0) {
        message_animation a{};
        a.animationType = BLINK;
        a.animationParams.blink.brightness  = 255;
        a.animationParams.blink.duration    = 500;
        a.animationParams.blink.repetitions = 3;
        a.animationParams.blink.startTime   = esp_timer_get_time() + 100000;
        msgHandler.sendAnimation(a, -1);

    } else if (strcmp(cmd, "blink_battery_all") == 0) {
        message_animation a{};
        a.animationType = BATTERY_BLINK;
        a.animationParams.blink.brightness  = 255;
        a.animationParams.blink.duration    = 500;
        a.animationParams.blink.repetitions = 3;
        a.animationParams.blink.startTime   = 0;
        msgHandler.sendAnimation(a, -1);

    } else if (strcmp(cmd, "strobe_all") == 0) {
        message_animation a{};
        a.animationType = STROBE;
        a.animationParams.strobe.frequency  = doc["frequency"].as<int>();
        a.animationParams.strobe.duration   = doc["duration"].as<int>();
        a.animationParams.strobe.hue        = doc["hue"].as<int>();
        a.animationParams.strobe.saturation = doc["saturation"].as<int>();
        a.animationParams.strobe.brightness = doc["brightness"].as<int>();
        a.animationParams.strobe.startTime  = esp_timer_get_time() + 1000000;
        msgHandler.sendAnimation(a, -1);

    } else if (strcmp(cmd, "sync") == 0) {
        msgHandler.setCurrentTimerIndex(doc["index"].as<int>());
        msgHandler.startTimerSyncTask();

    } else if (strcmp(cmd, "sync_all") == 0) {
        msgHandler.startAllTimerSyncTask();

    } else if (strcmp(cmd, "sync_fast") == 0) {
        msgHandler.startFastResyncTask();

    } else if (strcmp(cmd, "timer_test") == 0) {
        // one query is a single NTP sample, +-rtt/2 asymmetry noise. burst per
        // board, the UI keeps the min-rtt sample as the trustworthy one.
        xTaskCreatePinnedToCore([](void* pv) {
            MessageHandler& mh = *((MessageHandler*)pv);
            for (int i = 0; i < NUM_DEVICES; i++) {
                client_address a = mh.getItemFromAddressList(i);
                if (memcmp(a.address, MessageHandler::emptyAddress, 6) == 0) break;
                if (a.active != ACTIVE) continue;
                mh.addPeer(a.address);
                for (int s = 0; s < 8; s++) {
                    message_data q{};
                    q.messageType = MSG_TIMER_QUERY;
                    memcpy(q.targetAddress, a.address, 6);
                    WiFi.macAddress(q.senderAddress);
                    a = mh.getItemFromAddressList(i);
                    a.timerQuerySendTime = esp_timer_get_time();
                    mh.setItemFromAddressList(i, a);
                    esp_now_send(a.address, (uint8_t*)&q, ESPNOW_CLIENT_COMPAT_SIZE);
                    vTaskDelay(pdMS_TO_TICKS(40));
                }
                mh.removePeer(a.address);
            }
            vTaskDelete(NULL);
        }, "timerTest", 4096, &msgHandler, 2, NULL, 1);

    } else if (strcmp(cmd, "submit_positions") == 0) {
        msgHandler.setBoardPosition(doc["boardId"].as<int>(), doc["xpos"].as<float>(), doc["ypos"].as<float>());

    } else if (strcmp(cmd, "set_distance") == 0) {
        msgHandler.setBoardDistance(doc["boardId"] | -1, doc["distance"] | 0.0f);

    } else if (strcmp(cmd, "set_time") == 0) {
        struct tm t{};
        t.tm_year = doc["year"].as<int>() - 1900;
        t.tm_mon  = doc["month"].as<int>() - 1;
        t.tm_mday = doc["day"].as<int>();
        t.tm_hour = doc["hours"].as<int>();
        t.tm_min  = doc["minutes"].as<int>();
        t.tm_sec  = doc["seconds"].as<int>();
        struct timeval tv{ mktime(&t), 0 };
        settimeofday(&tv, NULL);
        setenv("TZ", "UTC", 1);
        tzset();
        prefs.putLong64("clock", (int64_t)tv.tv_sec);

    } else if (strcmp(cmd, "set_speaker_delay") == 0) {
        // measured with a latency test, the pi re-sends it on every connect
        int32_t us = doc["us"] | 0;
        msgHandler.setSpeakerDelayUs(us);
        prefs.putInt("speakerDelay", us);
        JsonDocument r; r["event"] = "speaker_delay"; r["us"] = us;
        serialSendDoc(r);

    } else if (strcmp(cmd, "set_sound_speed") == 0) {
        // from the air temperature on the pi, which re-sends it on every connect
        float mps = doc["mps"] | 343.0f;
        if (mps > 300.0f && mps < 380.0f) {
            msgHandler.setSoundSpeed(mps);
            prefs.putFloat("soundSpeed", mps);
        }
        JsonDocument r; r["event"] = "sound_speed"; r["mps"] = msgHandler.getSoundSpeed();
        serialSendDoc(r);

    } else if (strcmp(cmd, "set_sleep_time") == 0) {
        msgHandler.setSleepTime(doc["hours"].as<int>(), doc["minutes"].as<int>(), doc["seconds"].as<int>());
        prefs.putInt("sleepH", doc["hours"].as<int>());
        prefs.putInt("sleepM", doc["minutes"].as<int>());
        prefs.putInt("sleepS", doc["seconds"].as<int>());

    } else if (strcmp(cmd, "set_wakeup_time") == 0) {
        msgHandler.setWakeupTime(doc["hours"].as<int>(), doc["minutes"].as<int>(), doc["seconds"].as<int>());
        prefs.putInt("wakeH", doc["hours"].as<int>());
        prefs.putInt("wakeM", doc["minutes"].as<int>());
        prefs.putInt("wakeS", doc["seconds"].as<int>());

    } else if (strcmp(cmd, "sleep_until") == 0) {
        if (sleepUntilWaking) {
            wakeCancel = true;
            JsonDocument r; r["event"] = "sleep_until_error";
            r["detail"] = "cancelling the wake first, ask again in a moment";
            serialSendDoc(r);
        } else if (sleepUntilTaskHandle != NULL) {
            JsonDocument r; r["event"] = "sleep_until_error"; r["detail"] = "already running — cancel it first";
            serialSendDoc(r);
        } else if (sleepBroadcastTaskHandle != NULL) {
            JsonDocument r; r["event"] = "sleep_until_error"; r["detail"] = "the scheduled sleep phase is already running";
            serialSendDoc(r);
        } else {
            // skip_resync: fleet is already asleep (e.g. after a reboot) — skip the
            // opening resync (futile, and it falsely marks sleepers active) and go
            // straight to holding them down until the wake time
            int* target = new int[5]{ doc["hours"] | 0, doc["minutes"] | 0, doc["seconds"] | 0,
                                      (doc["skip_resync"] | false) ? 1 : 0, 0 };
            xTaskCreatePinnedToCore(sleepUntilTask, "sleepUntil", 4096, target, 1, &sleepUntilTaskHandle, 1);
        }

    } else if (strcmp(cmd, "sleep_now") == 0) {
        // "absolutely definitely put everyone to sleep NOW": no resync, no wake
        // time — just broadcast sleep and hold it until Wake Up Now. If a
        // scheduled/other sleep task is already holding them, that's fine — report
        // and do nothing rather than stacking tasks.
        // A verified wake still running is not "already sleeping" — asking for
        // sleep during one has to win, or the fleet is unreachable for up to
        // 20 minutes while the two broadcasts argue.
        if (sleepUntilWaking) {
            wakeCancel = true;
            JsonDocument r; r["event"] = "sleep_now_ok";
            r["detail"] = "cancelling the wake first, ask again in a moment";
            serialSendDoc(r);
        } else if (sleepUntilTaskHandle != NULL || sleepBroadcastTaskHandle != NULL) {
            JsonDocument r; r["event"] = "sleep_now_ok"; r["detail"] = "already sleeping";
            serialSendDoc(r);
        } else {
            // ack before spawning: if the task ever dies on startup the pi still
            // sees that the command was understood, instead of total silence
            JsonDocument r; r["event"] = "sleep_now_ok"; r["detail"] = "broadcasting sleep";
            serialSendDoc(r);
            int* target = new int[5]{ 0, 0, 0, 1, 1 }; // skipResync=1, indefinite=1
            xTaskCreatePinnedToCore(sleepUntilTask, "sleepUntil", 4096, target, 1, &sleepUntilTaskHandle, 1);
        }

    } else if (strcmp(cmd, "wake_cancel") == 0) {
        // stop a verified wake that has nothing left to wait for
        wakeCancel = true;
        JsonDocument r; r["event"] = "wake_cancel_ok";
        serialSendDoc(r);

    } else if (strcmp(cmd, "sleep_until_cancel") == 0) {
        if (sleepUntilTaskHandle != NULL) sleepUntilCancel = true;

    } else if (strcmp(cmd, "wake_now") == 0) {
        // cancel EVERY sleep activity and wake the whole fleet (manual hold, the
        // recurring scheduled phase, or a fail-closed-asleep fleet with nothing
        // broadcasting). The schedule override auto-clears at the next natural wake.
        triggerWakeAll();
        JsonDocument r; r["event"] = "wake_now_ok";
        serialSendDoc(r);

    } else if (strcmp(cmd, "set_manual_mode") == 0) {
        // fully manual sleep/wake: when on, the recurring schedule is ignored
        // entirely (never auto-sleeps) until turned off. Turning it on also wakes
        // the fleet now ("wake and don't sleep again until I say so").
        bool on = doc["active"] | false;
        manualMode = on;
        prefs.putBool("manualMode", on);
        if (on) triggerWakeAll();
        JsonDocument r; r["event"] = "manual_mode"; r["active"] = on;
        serialSendDoc(r);

    } else if (strcmp(cmd, "get_address_list") == 0) {
        emitAddressList();

    } else if (strcmp(cmd, "remove_device") == 0) {
        int index = doc["index"] | -1;
        if (msgHandler.getSettingTimer() || msgHandler.isFastResyncRunning() || msgHandler.isAllTimerSyncRunning()) {
            JsonDocument r; r["event"] = "remove_device_error";
            r["detail"] = "a sync is in progress, try again shortly";
            serialSendDoc(r);
        } else if (msgHandler.removeDeviceAt(index)) {
            JsonDocument r; r["event"] = "device_removed"; r["index"] = index;
            serialSendDoc(r);
            emitAddressList(); // indices shift, full dump is the only correct refresh
            // every board from the removed index onward now answers to a different
            // addressId — resync so each one's own position (MIDI octave, etc.)
            // matches its new slot instead of the one it was told before the shift
            msgHandler.startFastResyncTask();
        } else {
            JsonDocument r; r["event"] = "remove_device_error"; r["detail"] = "invalid index";
            serialSendDoc(r);
        }

    } else if (strcmp(cmd, "remove_all_devices") == 0) {
        if (msgHandler.getSettingTimer() || msgHandler.isFastResyncRunning() || msgHandler.isAllTimerSyncRunning()) {
            JsonDocument r; r["event"] = "remove_device_error";
            r["detail"] = "a sync is in progress, try again shortly";
            serialSendDoc(r);
        } else {
            msgHandler.removeAllDevices();
            JsonDocument r; r["event"] = "all_devices_removed";
            serialSendDoc(r);
            emitAddressList(); // empty list + numDevices 0
        }

    } else if (strcmp(cmd, "get_midi_params") == 0) {
        message_midi_params p = msgHandler.getMidiParams();
        JsonDocument r;
        r["minVal"] = p.valMin;   r["maxVal"] = p.valMax;
        r["minSat"] = p.satMin;   r["maxSat"] = p.satMax;
        r["hue"]    = p.hue;      r["saturation"] = p.saturation;
        r["rangeMin"] = p.rangeMin; r["rangeMax"] = p.rangeMax;
        r["minDb"]  = p.rmsMin;   r["maxDb"] = p.rmsMax;
        r["distance"] = p.distance; r["distanceSwitch"] = p.distanceSwitch;
        r["distanceMode"] = p.distanceMode; r["mode"] = p.mode;
        r["distanceEdge"] = p.distanceEdge;
        r["event"] = "midi_params";
        serialSendDoc(r);

    } else if (strcmp(cmd, "set_midi_params") == 0) {
        msgHandler.setMidiParams(
            doc["minVal"].as<int>(), doc["maxVal"].as<int>(),
            doc["minSat"].as<int>(), doc["maxSat"].as<int>(),
            doc["midiHue"].as<int>(), doc["midiSaturation"].as<int>(),
            doc["rangeMin"].as<int>(), doc["rangeMax"].as<int>(),
            doc["minDb"].as<float>(), doc["maxDb"].as<float>(),
            doc["mode"].as<int>(), doc["distance"].as<int>(),
            doc["distanceSwitch"].as<bool>(), doc["distanceMode"].as<int>(),
            doc["distanceEdge"] | 50); // missing from params saved before it existed

    } else if (strcmp(cmd, "get_darkroom_params") == 0) {
        message_darkroom_params p = msgHandler.getDarkroomParams();
        JsonDocument r;
        r["event"] = "darkroom_params";
        r["strobeMin"] = p.strobeMin; r["strobeMax"] = p.strobeMax;
        r["redlightMin"] = p.redlightMin; r["redlightMax"] = p.redlightMax;
        r["candlelightMin"] = p.candlelightMin; r["candlelightMax"] = p.candlelightMax;
        serialSendDoc(r);

    } else if (strcmp(cmd, "set_darkroom_params") == 0) {
        msgHandler.setDarkroomParams(
            doc["strobeMin"].as<int>(), doc["strobeMax"].as<int>(),
            doc["redlightMin"].as<int>(), doc["redlightMax"].as<int>(),
            doc["candlelightMin"].as<int>(), doc["candlelightMax"].as<int>(),
            doc["redLightEnabled"].as<bool>(), doc["candleLightEnabled"].as<bool>());

    } else if (strcmp(cmd, "get_system_info") == 0) {
        struct tm ti;
        char buf[32] = "not set";
        // timeout 0: the default blocks 5s while the clock is unset, tripping the loop() watchdog
        if (getLocalTime(&ti, 0)) snprintf(buf, sizeof(buf), "%02d:%02d:%02d", ti.tm_hour, ti.tm_min, ti.tm_sec);
        uint8_t mac[6]; WiFi.macAddress(mac);
        char macStr[18];
        snprintf(macStr, sizeof(macStr), "%02x:%02x:%02x:%02x:%02x:%02x",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        time_t nowEpoch;
        time(&nowEpoch);
        JsonDocument r;
        r["event"]        = "system_info";
        r["systemTime"]   = buf;
        r["epoch"]        = (long long)nowEpoch; // clock negotiation: pi adopts or donates
        r["macAddress"]   = macStr;
        r["built"]        = __DATE__ " " __TIME__; // which firmware the master runs
        r["sleepSet"]     = msgHandler.isSleepSet();
        r["sleepIn"]      = (long)(msgHandler.getSleepTime() / 1000);
        r["sleepDuration"]= (long)(msgHandler.getSleepDuration() / 1000);
        r["testMode"]     = msgHandler.getTestMode();
        r["manualMode"]   = manualMode; // recurring schedule disabled, sleep/wake fully manual
        // "sleeping" only while actually broadcasting sleep — once the wake
        // sequence starts (cancelled or target reached) the boards are
        // already on their way up, whatever the tail-end sentinel is still doing
        bool sleepUntilBroadcasting = (sleepUntilTaskHandle != NULL) && !sleepUntilWaking;
        r["sleepUntilActive"] = sleepUntilBroadcasting;
        // The recurring schedule broadcasting sleep looks exactly like a dead
        // fleet from outside — boards sync, nap, and go deaf — and nothing here
        // reported it, so it was the one sleep state you could not see.
        r["sleepPhaseActive"] = (sleepBroadcastTaskHandle != NULL);
        r["inSleepWindow"]    = msgHandler.isInSleepPhase();
        r["sleepUntilWaking"] = sleepUntilWaking; // true during either task's verified wake
        if (sleepUntilBroadcasting) {
            r["sleepUntilIndefinite"] = prefs.getBool("suIndef", false); // "sleep now", no wake time
            r["sleepUntilHours"]   = prefs.getInt("suH", 0);
            r["sleepUntilMinutes"] = prefs.getInt("suM", 0);
        }
        if (sleepUntilWaking) {
            r["wakeReturned"] = sleepUntilReturned;
            r["wakeExpected"] = sleepUntilExpected;
        }
        serialSendDoc(r);

    } else if (strcmp(cmd, "calibration_start") == 0)    { msgHandler.startCalibrationMaster(); }
    else if (strcmp(cmd, "calibration_cancel") == 0)     { msgHandler.cancelCalibration(); }
    else if (strcmp(cmd, "calibration_reset") == 0)      { msgHandler.resetCalibration(); }
    else if (strcmp(cmd, "calibration_continue") == 0)   { msgHandler.continueCalibration(doc["x"].as<float>(), doc["y"].as<float>()); }
    else if (strcmp(cmd, "calibration_end") == 0)        { msgHandler.endCalibration(); }
    else if (strcmp(cmd, "calibration_test") == 0)       { msgHandler.testCalibration(); }
    else if (strcmp(cmd, "calibration_calibrate") == 0)  { msgHandler.commandCalibrate(doc["boardId"].as<int>()); }
    else if (strcmp(cmd, "chirp_position") == 0)         { msgHandler.chirpAtPosition(doc["x"].as<float>(), doc["y"].as<float>()); }
    else if (strcmp(cmd, "dist_cal_start") == 0)         { msgHandler.startDistanceCalibrationMaster(); }
    else if (strcmp(cmd, "dist_cal_continue") == 0)      { msgHandler.continueDistanceCalibration(); }
    else if (strcmp(cmd, "dist_cal_end") == 0)           { msgHandler.endDistanceCalibration(); }
    else if (strcmp(cmd, "dist_cal_cancel") == 0)        { msgHandler.cancelCalibration(); }
    else if (strcmp(cmd, "dist_cal_abort") == 0)         { msgHandler.abortDistanceCalibration(); }
    else if (strcmp(cmd, "dist_cal_boards") == 0) {
        static int ids[NUM_DEVICES];
        int n = 0;
        for (JsonVariant v : doc["ids"].as<JsonArray>()) {
            if (n < NUM_DEVICES) ids[n++] = v.as<int>();
        }
        msgHandler.recalibrateDistances(ids, n);
    }
    else if (strcmp(cmd, "distance_view") == 0) {
        const char* mode = doc["mode"] | "off";
        msgHandler.showDistanceView(strcmp(mode, "bands") == 0 ? 1 : strcmp(mode, "radius") == 0 ? 2 : 0,
                                    doc["lo"] | 0.0f, doc["hi"] | 0.0f, doc["bands"] | 6, doc["palette"] | 0,
                                    doc["radius"] | 0.0f, doc["brightness"] | 120, doc["seconds"] | 300,
                                    doc["unmeasured"] | true, doc["fresh"] | true);
    }
    else if (strcmp(cmd, "distance_wave") == 0) {
        float speed = doc["speed"] | 1.0f;
        if (speed < 0.05f) speed = 0.05f;
        int duration = constrain(doc["duration"] | 200, 20, 2000);
        int sent = msgHandler.sendDistanceWave(speed, duration, constrain(doc["brightness"] | 255, 1, 255));
        JsonDocument r;
        r["event"]   = "distance_wave";
        r["boards"]  = sent;   // -1: refused, a chirp burst is running
        r["seconds"] = sent > 0 ? msgHandler.getMaxDistanceFromCenter() / speed : 0;
        serialSendDoc(r);
    }
    else if (strcmp(cmd, "ota_update") == 0)             { msgHandler.startOTAUpdateTask(); }
    else if (strcmp(cmd, "ota_board") == 0) {
        // answered either way, so the pi can tell a board we have no address
        // for from a master too old to know this command
        int boardId = doc["boardId"] | -1;
        JsonDocument r; r["event"] = "ota_sent"; r["boardId"] = boardId;
        r["ok"] = msgHandler.sendOtaRequest(boardId);
        serialSendDoc(r);
    }
    else if (strcmp(cmd, "set_ota_url") == 0) {
        const char* url = doc["url"] | "";
        msgHandler.setOtaUrl(url);
    }
    else if (strcmp(cmd, "set_ota_wifi") == 0) {
        // the pi tells us which of its networks is up; we pass it on with every
        // OTA request rather than storing it anywhere it could go stale
        msgHandler.setOtaWifi(doc["ssid"] | "", doc["password"] | "");
    }
    else if (strcmp(cmd, "reannounce") == 0)             { msgHandler.broadcastReannounce(); }
    else if (strcmp(cmd, "reset_system") == 0) {
        // A reset comes back awake. Otherwise a "sleep now" left in NVS resumes
        // on the very next boot and the freshly reset installation sits dark,
        // and manual mode would keep ignoring the schedule afterwards.
        prefs.putBool("suActive", false);
        prefs.putBool("suIndef", false);
        prefs.putBool("manualMode", false);
        manualMode = false;
        sleepScheduleOverride = false;
        msgHandler.resetSystem();
    }
    else if (strcmp(cmd, "reset_clients") == 0)          { msgHandler.broadcastResetClients(); }
    else if (strcmp(cmd, "reset_client") == 0)           { msgHandler.resetClient(doc["boardId"] | -1); }
    else if (strcmp(cmd, "reset_chirp") == 0) {
        // createCommandMessage(.., false) already addresses the chirp device
        message_data m = msgHandler.createCommandMessage(CMD_RESET_SYSTEM, false);
        msgHandler.pushToSendQueue(m);
        JsonDocument r; r["event"] = "reset_chirp_ok";
        serialSendDoc(r);
    }

    else if (strcmp(cmd, "toggle_test_mode") == 0) {
        bool next = !msgHandler.getTestMode();
        float spacing = doc["spacing"] | 1.0f;
        msgHandler.setTestMode(next, spacing);
        JsonDocument r;
        r["event"]    = "test_mode";
        r["testMode"] = next;
        serialSendDoc(r);

    } else if (strcmp(cmd, "toggle_logging") == 0) {
        g_loggingEnabled = !g_loggingEnabled;
        JsonDocument r;
        r["event"]   = "logging";
        r["logging"] = g_loggingEnabled;
        serialSendDoc(r);

    } else if (strcmp(cmd, "command_message") == 0) {
        int boardId = doc["boardId"].as<int>();
        message_data msg = msgHandler.createCommandMessage(CMD_MESSAGE, false);
        memcpy(msg.targetAddress, msgHandler.getItemFromAddressList(boardId).address, 6);
        msgHandler.pushToSendQueue(msg);

    } else if (strcmp(cmd, "factory_reset") == 0) {
        if (LittleFS.exists("/clientAddress")) LittleFS.remove("/clientAddress");
        ESP.restart();

    } else if (strcmp(cmd, "set_maintenance_mode") == 0) {
        bool active = doc["active"].as<bool>();
        msgHandler.setAdminPresent(active ? millis() : 0);
        if (!active) {
            // tell all clients to stop shimmering
            message_animation stopAnim;
            stopAnim.animationType = OFF;
            msgHandler.sendAnimation(stopAnim, -1);
        }
        JsonDocument r;
        r["event"]  = "maintenance_mode";
        r["active"] = active;
        serialSendDoc(r);

    } else if (strcmp(cmd, "shimmer") == 0) {
        int boardId = doc["boardId"] | -1;
        message_animation anim = ledInstance.createCandle(esp_timer_get_time() + 100000, 30000, 30, 80, 30);
        msgHandler.sendAnimation(anim, boardId);

    } else if (strcmp(cmd, "mic_test") == 0) {
        // boardId -1 asks the whole fleet; replies arrive as mic_test events
        int boardId = doc["boardId"] | -1;
        message_data m = msgHandler.createCommandMessage(CMD_MIC_TEST, boardId < 0);
        if (boardId >= 0) memcpy(m.targetAddress, msgHandler.getItemFromAddressList(boardId).address, 6);
        msgHandler.pushToSendQueue(m);

    } else if (strcmp(cmd, "test_chirp") == 0) {
        // straight to the sound device, no calibration state touched — this is
        // for hearing the chirp, not for measuring anything with it. Broadcast:
        // unicast goes to the address learned from its announce, and a master
        // that never heard one sent it nowhere — the very case this is for
        // debugging. Clients ignore CMD_TEST_CHIRP.
        message_data m = msgHandler.createCommandMessage(CMD_TEST_CHIRP, true);
        msgHandler.pushToSendQueue(m);

    } else if (strcmp(cmd, "latency_burst") == 0) {
        msgHandler.startLatencyBurst(doc["boardId"] | 0);

    } else if (strcmp(cmd, "health_ping") == 0) {
        // one board per command: the pi asks, counts the answer or the silence,
        // and decides for itself whether to ask again. boardId -1 asks everyone
        // at once, which is quick but tells you nothing about who stayed quiet.
        int boardId = doc["boardId"] | -1;
        message_data m = msgHandler.createCommandMessage(CMD_HEALTH_PING, boardId < 0);
        if (boardId >= 0) memcpy(m.targetAddress, msgHandler.getItemFromAddressList(boardId).address, 6);
        msgHandler.pushToSendQueue(m);

    } else if (strcmp(cmd, "hearth") == 0) {
        // no need to stop the idle loop, HEARTH marks itself endless and the
        // loop waits it out — and so resumes by itself once it is switched off
        message_animation anim;
        anim.animationType = HEARTH;
        anim.animationParams.hearth.minBurnS     = doc["minBurnS"]     | 60;
        anim.animationParams.hearth.maxBurnS     = doc["maxBurnS"]     | 180;
        anim.animationParams.hearth.minDarkS     = doc["minDarkS"]     | 15;
        anim.animationParams.hearth.maxDarkS     = doc["maxDarkS"]     | 50;
        anim.animationParams.hearth.fadeInMs     = doc["fadeInMs"]     | 1800;
        anim.animationParams.hearth.fadeOutMs    = doc["fadeOutMs"]    | 2500;
        anim.animationParams.hearth.hue          = doc["hue"]          | 20;
        anim.animationParams.hearth.hueVariance  = doc["hueVariance"]  | 6;
        anim.animationParams.hearth.saturation   = doc["saturation"]   | 230;
        anim.animationParams.hearth.brightness   = doc["brightness"]   | 70;
        anim.animationParams.hearth.flarePercent = doc["flarePercent"] | 3;
        msgHandler.sendAnimation(anim, doc["boardId"] | -1);

    } else if (strcmp(cmd, "drift") == 0) {
        msgHandler.startDrift();

    } else if (strcmp(cmd, "set_drift") == 0) {
        // kept in prefs: the idle loop plays it without the pi
        animation_drift p = msgHandler.getDriftParams();
        p.minValue = constrain(doc["min"] | (int)p.minValue, 0, 255);
        p.maxValue = constrain(doc["max"] | (int)p.maxValue, 0, 255);
        p.glowS    = constrain(doc["glowS"] | (int)p.glowS, 0, 3600);
        p.restS    = constrain(doc["restS"] | (int)p.restS, 0, 3600);
        p.palette  = constrain(doc["palette"] | (int)p.palette, 0, DRIFT_PALETTES - 1);
        p.speed    = constrain(doc["speed"] | (int)p.speed, 1, 60);
        p.turnMinS = constrain(doc["turnMinS"] | (int)p.turnMinS, 1, 120);
        p.turnMaxS = constrain(doc["turnMaxS"] | (int)p.turnMaxS, 1, 120);
        if (p.turnMinS > p.turnMaxS) std::swap(p.turnMinS, p.turnMaxS);
        msgHandler.setDriftParams(p);
        prefs.putBytes("drift", &p, sizeof(p));

    } else if (strcmp(cmd, "bioluminescence") == 0) {
        message_animation anim;
        anim.animationType = BIOLUMINESCENCE;
        anim.animationParams.bioluminescence.minInterval  = doc["minInterval"]  | 2000;
        anim.animationParams.bioluminescence.maxInterval  = doc["maxInterval"]  | 8000;
        anim.animationParams.bioluminescence.fadeDuration = doc["fadeDuration"] | 1500;
        anim.animationParams.bioluminescence.repetitions  = doc["repetitions"]  | 0;
        anim.animationParams.bioluminescence.hue          = doc["hue"]          | 140;
        anim.animationParams.bioluminescence.hueVariance  = doc["hueVariance"]  | 20;
        anim.animationParams.bioluminescence.saturation   = doc["saturation"]   | 220;
        anim.animationParams.bioluminescence.brightness   = doc["brightness"]   | 80;
        msgHandler.sendAnimation(anim, -1);

    } else if (strcmp(cmd, "breath") == 0) {
        message_animation anim;
        anim.animationType = BREATH;
        anim.animationParams.breath.cycleDuration = doc["cycleDuration"] | 4000;
        anim.animationParams.breath.spreadDelay   = doc["spreadDelay"]   | 2000;
        anim.animationParams.breath.repetitions   = doc["repetitions"]   | 0;
        anim.animationParams.breath.hue           = doc["hue"]           | 96;
        anim.animationParams.breath.saturation    = doc["saturation"]    | 180;
        anim.animationParams.breath.brightness    = doc["brightness"]    | 200;
        msgHandler.sendBreath(anim, doc["waveEvery"] | 0);
    } else if (strcmp(cmd, "candle_all") == 0) {
        message_animation anim;
        anim.animationType = CANDLE;
        anim.animationParams.candle.startTime  = esp_timer_get_time() + 500000ULL;
        anim.animationParams.candle.duration   = 0; // 0 = loop forever
        anim.animationParams.candle.hue        = doc["hue"]        | 20;
        anim.animationParams.candle.saturation = doc["saturation"] | 210;
        anim.animationParams.candle.value      = doc["brightness"] | 180;
        msgHandler.sendAnimation(anim, -1);

    } else if (strcmp(cmd, "aubio_shimmer") == 0) {
        message_animation anim;
        anim.animationType = BACKGROUND_SHIMMER;
        anim.animationParams.backgroundShimmer.hue        = doc["hue"]        | 22;
        anim.animationParams.backgroundShimmer.saturation = doc["saturation"] | 255;
        anim.animationParams.backgroundShimmer.value      = doc["value"]      | 0;
        msgHandler.musicTakeover();
        if (anim.animationParams.backgroundShimmer.value > 0) {
            msgHandler.sendReach(anim.animationParams.backgroundShimmer.value);
        }
        msgHandler.sendAnimation(anim, -1);     // direct broadcast (latency-sensitive fast path)
        const unsigned long long now = millis();
        msgHandler.setLastMidiTime(now);        // keep the idle animation loop suppressed
        const int muse = doc["muse"] | 0;   // 1 worn, 2 the waiting glow
        if (muse) {
            headbandAt = now;
            headbandWaiting = muse == 2;
        }

    } else if (strcmp(cmd, "headband_done") == 0) {
        // the headband stopped sending: unless someone sang since, straight back
        // to what played before it, not five minutes of dark
        if (headbandAt != 0 && msgHandler.getLastMidiTime() == headbandAt) resumeAfterMusic("The headband is done");

    } else if (strcmp(cmd, "aubio_midi") == 0) {
        message_animation anim;
        anim.animationType = MIDI;
        anim.animationParams.midi.note       = doc["note"]     | 0;
        anim.animationParams.midi.velocity   = doc["velocity"] | 0;
        anim.animationParams.midi.instrument = 0; // mic
        anim.animationParams.midi.hue        = doc["hue"]        | 18;
        anim.animationParams.midi.saturation = doc["saturation"] | 102;
        msgHandler.musicTakeover();
        msgHandler.sendAnimation(anim, -1);
        msgHandler.setLastMidiTime(millis());

    } else if (strcmp(cmd, "keyboard_midi") == 0) {
        message_animation anim;
        anim.animationType = MIDI;
        anim.animationParams.midi.note       = doc["note"]     | 0;
        anim.animationParams.midi.velocity   = doc["velocity"] | 0;
        anim.animationParams.midi.instrument = 1; // keyboard
        anim.animationParams.midi.hue        = doc["hue"]        | 18;
        anim.animationParams.midi.saturation = doc["saturation"] | 102;
        msgHandler.musicTakeover();
        msgHandler.sendAnimation(anim, -1);
        msgHandler.setLastMidiTime(millis());

    } else if (strcmp(cmd, "identify") == 0) {
        JsonDocument r;
        r["event"] = "identity";
        r["role"]  = "master";
        serialSendDoc(r);

    } else if (strcmp(cmd, "sustain_pedal") == 0) {
        // sustain pedal: value >= 64 = down, < 64 = up
        // extend animation decay when pedal is held — placeholder for future effect

    } else if (strcmp(cmd, "test_sleep_cancel") == 0) {
        if (sleepTestTaskHandle != NULL) sleepTestCancel = true;

    } else if (strcmp(cmd, "test_sleep_cycle") == 0) {
        if (sleepTestTaskHandle != NULL) {
            JsonDocument r; r["event"] = "sleep_test_busy";
            serialSendDoc(r);
            return;
        }
        struct SleepTestParams { int sleepDurationS; int phaseDurationS; };
        auto* p = new SleepTestParams{
            doc["sleep_duration_s"] | 15,
            doc["phase_duration_s"] | 60
        };
        sleepTestCancel = false;
        xTaskCreatePinnedToCore([](void* pv) {
            auto* params = (SleepTestParams*)pv;
            int sleepDurationS = params->sleepDurationS;
            int phaseDurationS = params->phaseDurationS;
            delete params;

            auto emit = [](const char* event, JsonDocument& extra) {
                extra["event"] = event;
                serialSend(extra);
            };

            // 1. Snapshot clients
            int total = 0;
            for (int i = 0; i < NUM_DEVICES; i++) {
                if (memcmp(msgHandler.getItemFromAddressList(i).address,
                           MessageHandler::emptyAddress, 6) == 0) break;
                total++;
            }
            { JsonDocument r; r["clients"] = total;
              r["sleep_duration_s"] = sleepDurationS;
              r["phase_duration_s"] = phaseDurationS;
              emit("sleep_test_start", r); }

            // 2. Fast resync
            unsigned long t0 = millis();
            { JsonDocument r; emit("sleep_test_resync_start", r); }
            msgHandler.startFastResyncTask();
            while (msgHandler.isFastResyncRunning())
                vTaskDelay(pdMS_TO_TICKS(100));
            { JsonDocument r; r["elapsed_ms"] = (long)(millis() - t0);
              emit("sleep_test_resync_done", r); }
            vTaskDelay(pdMS_TO_TICKS(3000)); // clients still blink/settle after a resync — give them 3s before the first sleep broadcast

            // 3. Broadcast sleep for phaseDurationS
            // Enforce minimum so clients cycle through at least 2 sleep periods
            if (phaseDurationS < sleepDurationS * 2 + 5)
                phaseDurationS = sleepDurationS * 2 + 5;

            unsigned long long durationMicros = (unsigned long long)sleepDurationS * 1000000ULL;
            unsigned long phaseStart = millis();
            int broadcasts = 0;
            int nextCycleLog = sleepDurationS; // log a heartbeat every sleepDurationS seconds
            bool wokeReported[NUM_DEVICES] = {}; // one report per board, not one per second
            // We know sleep was sent — just hold that assumption and watch the existing
            // keepalive bookkeeping: every message from a board (10 min status broadcast,
            // announce, sync) bumps lastUpdateTime, so a bump mid-phase means not sleeping.
            unsigned long lastSeen[NUM_DEVICES] = {};
            for (int i = 0; i < NUM_DEVICES; i++) {
                client_address a = msgHandler.getItemFromAddressList(i);
                if (memcmp(a.address, MessageHandler::emptyAddress, 6) == 0) break;
                lastSeen[i] = a.lastUpdateTime;
            }
            { JsonDocument r;
              r["phase_duration_s"] = phaseDurationS;
              r["cycles_expected"] = phaseDurationS / sleepDurationS;
              emit("sleep_test_broadcast_start", r); }

            while (!sleepTestCancel && millis() - phaseStart < (unsigned long)phaseDurationS * 1000) {
                msgHandler.sendSleepWakeupMessage(durationMicros);
                broadcasts++;
                vTaskDelay(pdMS_TO_TICKS(1000));

                long elapsedS = (long)((millis() - phaseStart) / 1000);

                // Check for unexpected wakeups — any ACTIVE client mid-phase means
                // they woke up and didn't receive the sleep rebroadcast in time.
                for (int i = 0; i < NUM_DEVICES; i++) {
                    client_address a = msgHandler.getItemFromAddressList(i);
                    if (memcmp(a.address, MessageHandler::emptyAddress, 6) == 0) break;
                    // settle window: gotTimer confirmations from the resync trail in for
                    // a second or two, and clients blink ~3 s before actually sleeping —
                    // keep refreshing the baseline instead of flagging those
                    if (elapsedS <= 5) { lastSeen[i] = a.lastUpdateTime; continue; }
                    if (a.lastUpdateTime != lastSeen[i] && !wokeReported[i]) {
                        wokeReported[i] = true;
                        JsonDocument r;
                        r["id"] = i;
                        r["elapsed_ms"] = (long)(millis() - phaseStart);
                        emit("sleep_test_unexpected_wakeup", r);
                    }
                }

                // Heartbeat at each expected sleep cycle boundary
                if (elapsedS >= nextCycleLog) {
                    JsonDocument r;
                    r["broadcasts"] = broadcasts;
                    r["elapsed_s"] = elapsedS;
                    r["cycle"] = elapsedS / sleepDurationS;
                    emit("sleep_test_cycle_heartbeat", r);
                    nextCycleLog += sleepDurationS;
                }
            }
            if (sleepTestCancel) {
                // cancel = end the phase early but still run the wake-up sequence,
                // otherwise sleeping boards fail closed and nap indefinitely
                sleepTestCancel = false;
                JsonDocument r;
                r["elapsed_ms"] = (long)(millis() - phaseStart);
                emit("sleep_test_cancelled", r);
            }
            { JsonDocument r;
              r["broadcasts"] = broadcasts;
              r["elapsed_ms"] = (long)(millis() - phaseStart);
              emit("sleep_test_broadcast_end", r); }

            // 4. Wake-up: mark all inactive, reannounce, wait for clients to return
            msgHandler.setAddressListInactive();
            msgHandler.broadcastReannounce();
            { JsonDocument r; emit("sleep_test_waiting_for_wakeup", r); }

            unsigned long wakeStart = millis();
            // chunk + mac announce stagger (<=29s) + sync time, so stragglers aren't false "missing"
            unsigned long waitMaxMs = ((unsigned long)sleepDurationS + 90) * 1000;
            int returned = 0;
            int tick = 0;
            while (millis() - wakeStart < waitMaxMs) {
                if (sleepTestCancel) break; // second cancel aborts even the wake wait
                // wake sentinel every 2 s — fail-closed clients re-sleep through silence
                if (tick++ % 4 == 0) msgHandler.sendSleepWakeupMessage(0);
                // Count active clients
                int active = 0;
                for (int i = 0; i < NUM_DEVICES; i++) {
                    if (memcmp(msgHandler.getItemFromAddressList(i).address,
                               MessageHandler::emptyAddress, 6) == 0) break;
                    if (msgHandler.getActiveStatus(i) == ACTIVE) active++;
                }
                if (active > returned) {
                    returned = active;
                    JsonDocument r;
                    r["returned"] = returned;
                    r["expected"] = total;
                    r["elapsed_ms"] = (long)(millis() - wakeStart);
                    emit("sleep_test_client_back", r);
                }
                if (returned >= total) break;
                vTaskDelay(pdMS_TO_TICKS(500));
            }

            // 5. List any missing clients
            { JsonDocument r;
              r["expected"] = total;
              r["returned"] = returned;
              r["elapsed_ms"] = (long)(millis() - wakeStart);
              JsonArray missing = r["missing_ids"].to<JsonArray>();
              for (int i = 0; i < NUM_DEVICES; i++) {
                  if (memcmp(msgHandler.getItemFromAddressList(i).address,
                             MessageHandler::emptyAddress, 6) == 0) break;
                  if (msgHandler.getActiveStatus(i) != ACTIVE) missing.add(i);
              }
              r["success"] = (returned == total);
              emit("sleep_test_done", r); }

            // Unlike production sleep/sleep_until, this test never calls
            // startBroadcastSettleTask() (heavier than a test needs), so
            // without this a straggler that missed every sentinel packet
            // would sit in silence until the idle-animation timeout (minutes)
            // gives it something else to catch. Resume broadcasting now.
            msgHandler.startAnimationLoopTask();

            sleepTestTaskHandle = NULL;
            vTaskDelete(NULL);
        }, "sleepTest", 8192, p, 1, &sleepTestTaskHandle, 1);

    } else {
        // Nothing matched. Say so: a silently ignored command is indistinguishable
        // from a line that never arrived, which is exactly what made sleep_now
        // impossible to diagnose from the pi side.
        JsonDocument r; r["event"] = "unknown_cmd"; r["cmd"] = cmd;
        serialSendDoc(r);
    }
}

// ─────────────────────────────────────────────────────────────────────────────

#ifdef EMERGENCY_BREATH
// Its first 10 s only switch the lamps off, once a second: powered for a few
// seconds and unplugged again, the master leaves them dark. Then the fleet is
// woken, unless the schedule says night, which reannounces it, so every board is
// synced to this boot's clock and handed its distance again; then the breath.
static volatile bool emergencyOffDone = false;

static void emergencyOffTask(void*) {
    message_animation off{};
    off.animationType = OFF;
    for (int i = 0; i < 10; i++) {
        msgHandler.sendAnimation(off, -1);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!(msgHandler.isInSleepPhase() && !manualMode)) triggerWakeAll();
    emergencyOffDone = true;
    vTaskDelete(NULL);
}
#endif

void setup()
{
    Serial.setRxBufferSize(2048); // default 256 holds ~5 music messages — a burst during a loop stall would overflow
    Serial.setTxBufferSize(4096);
    Serial.begin(115200);
    // Only the serialOut task writes, so a write may wait for the pi without
    // stalling anything else; with 0 a full buffer spun until the pi read again.
    // Once a write gets nowhere for this long the driver takes the pi for gone
    // and throws away all but the newest 4 KB: at 50 ms a hiccup on the pi during
    // a calibration's results cut 9 KB out of the middle of them.
    Serial.setTxTimeoutMs(500);
    serialStart();
    delay(500);

#ifndef EMERGENCY_BREATH
    // on a charger there is no pi to wait for, and the emergency-master's first
    // OFF should be out within the few seconds someone powers it to switch off
    unsigned long long startTime = millis();
    while (!Serial) {
        if (millis() - startTime > 3000) break;
    }
#endif

    // format on fail, as the client already does — the crash-reboots corrupted at
    // least one board's filesystem, and limping on with lfs_started = false means
    // the address list silently stops persisting across reboots
    if (!LittleFS.begin(true)) {
        Serial.println("LittleFS mount failed");
        lfs_started = false;
    }

    // Default RC_SLOW, as on the client since 1922d04. 8MD256 runs the RTC slow
    // clock at 31.25 kHz instead of ~136 kHz, and esptool resets these chips by
    // driving the RTC watchdog — "Hard resetting with RTC WDT" — so its reset
    // pulse was timed against a clock 4.4x faster than the one actually running.
    // That is why the master, alone among the boards, would not come back after
    // a flash and could not be driven into the bootloader at all, while the
    // clients reset cleanly. The master never sleeps, so the slow clock bought
    // it nothing to begin with.
    WiFi.mode(WIFI_STA);
    // A warm ESP.restart() leaves the wifi driver part-way through teardown, so
    // esp_now_init() can fail here where it succeeds on a cold boot. setup() used
    // to give up and return on that — starting no tasks at all and leaving the
    // board powered but completely inert, which is why "reboot all" stranded
    // boards that the physical reset button brought back fine. Retry, and if it
    // truly will not come up, reboot rather than sit there dead.
    esp_err_t nowErr = ESP_FAIL;
    for (int attempt = 0; attempt < 10 && nowErr != ESP_OK; attempt++) {
        esp_now_deinit();                             // no-op if it was never up
        nowErr = esp_now_init();
        if (nowErr != ESP_OK) {
            ESP_LOGW("BOOT", "esp_now_init failed (%d), retry %d/10", (int)nowErr, attempt + 1);
            delay(200);
        }
    }
    if (nowErr != ESP_OK) {
        ESP_LOGE("BOOT", "esp_now_init never came up, restarting");
        delay(500);
        ESP.restart();
    }


    delay(1000);
    ledInstance.setup();
    msgHandler.setup(ledInstance);
#ifdef EMERGENCY_BREATH
    xTaskCreatePinnedToCore(emergencyOffTask, "emergencyOff", 4096, NULL, 1, NULL, 1);
#endif

    // Restore clock + sleep schedule from NVS — the pi may be offline for hours.
    // The clock checkpoint is at most ~5 min stale after a crash, but off by the
    // full outage after a power cut; the pi corrects it whenever it reconnects.
    prefs.begin("sparkles");
    manualMode = prefs.getBool("manualMode", false); // fully-manual sleep persists across reboots
    time_t savedClock = (time_t)prefs.getLong64("clock", 0);
    if (savedClock > 1700000000) {
        struct timeval tv{ savedClock, 0 };
        settimeofday(&tv, NULL);
        setenv("TZ", "UTC", 1);
        tzset();
    }
    msgHandler.setSpeakerDelayUs(prefs.getInt("speakerDelay", 0));
    msgHandler.setSoundSpeed(prefs.getFloat("soundSpeed", 343.0f));
    prefs.getString("ambient", "").toCharArray(lastAmbientCmd, sizeof(lastAmbientCmd));
    {
        animation_drift drift;
        if (prefs.getBytesLength("drift") == sizeof(drift)) {
            prefs.getBytes("drift", &drift, sizeof(drift));
            msgHandler.setDriftParams(drift);
        }
    }
    if (prefs.isKey("sleepH")) {
        msgHandler.setSleepTime(prefs.getInt("sleepH"), prefs.getInt("sleepM"), prefs.getInt("sleepS"));
        msgHandler.setWakeupTime(prefs.getInt("wakeH"), prefs.getInt("wakeM"), prefs.getInt("wakeS"));
    }
    // A "sleep until HH:MM" that was active when the master lost power (the
    // exact pack-up/power-cycle case this feature is for) resumes here —
    // recomputed against the restored clock, so it just continues counting
    // down to the same target rather than being silently dropped.
    //
    // But if the target has ALREADY passed (a dismantle-and-return gap longer
    // than planned — packed up "sleep until 10" and didn't power back on
    // until well past 10), rolling to tomorrow would be wrong: the one-shot
    // command's intent was "this near-term time", not "every night going
    // forward" (that's what the recurring schedule above is for). Drop it
    // instead — normal boot resumes, the idle animation loop starts, and any
    // client still asleep from before wakes on its own next listen window via
    // the "master's alive but not saying sleep" fallback.
#ifdef EMERGENCY_BREATH
    // a sleep_now or sleep_until held from before would keep the fleet dark, and
    // only the pi's Wake Up Now ends one
    prefs.putBool("suActive", false);
#endif
    if (prefs.getBool("suActive", false)) {
        bool indef = prefs.getBool("suIndef", false);
        bool alreadyPassed = false;
        if (!indef) secondsUntilTimeOfDay(prefs.getInt("suH", 0), prefs.getInt("suM", 0), prefs.getInt("suS", 0), &alreadyPassed);
        if (alreadyPassed) {
            ESP_LOGI("MSG", "Sleep-until target already passed by the time we rebooted, dropping it");
            prefs.putBool("suActive", false);
        } else {
            // boot-resume: the fleet has been asleep the whole time we were off, so
            // skip the opening resync (skip_resync = 1). indefinite carries through
            // so a rebooted 'sleep now' keeps holding until Wake Up Now.
            int* target = new int[5]{ prefs.getInt("suH", 0), prefs.getInt("suM", 0),
                                      prefs.getInt("suS", 0), 1, indef ? 1 : 0 };
            xTaskCreatePinnedToCore(sleepUntilTask, "sleepUntil", 4096, target, 1, &sleepUntilTaskHandle, 1);
        }
    }

    // Nothing else on boot: no reannounce, no sync sweep. A power cycle does
    // reset the master's esp_timer and leave every client holding a stale
    // offset, but recovering that here means inviting the whole fleet to
    // re-announce, and every announce costs a sequential per-client sync.
    // Clients resync themselves when they announce after their next wake from
    // sleep. Until then a stale offset makes their animations fire immediately
    // instead of in step (calculateMicrosUntilStart clamps both directions, so
    // nothing freezes) — visibly sloppy, never dead. Sync Fast from the
    // dashboard forces the whole fleet back into step on demand.

    // Why we restarted, on every boot. A reboot loop is otherwise invisible from
    // the pi side: the log just starts over with no hint whether it was a panic,
    // the loop watchdog (5 s, panic mode) or a brownout.
    {
        const char* why = "unknown";
        switch (esp_reset_reason()) {
            case ESP_RST_POWERON:  why = "power_on";   break;
            case ESP_RST_SW:       why = "software";   break; // ESP.restart(), e.g. reset_system
            case ESP_RST_PANIC:    why = "panic";      break;
            case ESP_RST_INT_WDT:  why = "int_wdt";    break;
            case ESP_RST_TASK_WDT: why = "task_wdt";   break; // loop() stalled past 5 s
            case ESP_RST_WDT:      why = "other_wdt";  break;
            case ESP_RST_BROWNOUT: why = "brownout";   break; // supply sagged
            case ESP_RST_DEEPSLEEP: why = "deepsleep"; break;
            case ESP_RST_EXT:      why = "external";   break;
            default: break;
        }
        JsonDocument r;
        r["event"]  = "boot";
        r["reason"] = why;
        r["version"] = VERSION;
        serialSendDoc(r);
        ESP_LOGW("BOOT", "Reset reason: %s", why);
    }

    // no webserver, the serial bridge handles all communication
    enableLoopWDT(); // if loop() stalls past the watchdog timeout, panic with a backtrace
}

void loop()
{
    // Read serial commands from Pi
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\n') {
            while (serialLineLen > 0 && serialLineBuffer[serialLineLen - 1] == '\r') serialLineLen--;
            serialLineBuffer[serialLineLen] = '\0';
            if (serialLineLen > 0) {
                handleSerialCommand(serialLineBuffer);
            }
            serialLineLen = 0;
        } else if (serialLineLen < sizeof(serialLineBuffer) - 1) {
            serialLineBuffer[serialLineLen++] = c;
        } else {
            serialLineLen = 0; // overrun, drop the line
        }
    }

    // a pi that went quiet without a headband_done: the headband hands back anyway
    if (headbandAt != 0 && msgHandler.getLastMidiTime() == headbandAt && millis() - headbandAt > HEADBAND_IDLE_MS) {
        resumeAfterMusic("The headband went quiet");
    }

    if (lastTick + 5000 < millis()) {
        lastTick = millis();

#ifdef EMERGENCY_BREATH
        // whenever nothing else has the lamps: after the boot's wake (or 3 min
        // into it), after every night, after a MIDI device took them over
        const bool asleep = (msgHandler.isInSleepPhase() && !sleepScheduleOverride && !manualMode) ||
                            sleepBroadcastTaskHandle != NULL || sleepUntilTaskHandle != NULL;
        const bool waking = wakeNowTaskHandle != NULL && millis() < EMERGENCY_FIRST_START_MS;
        // with no list it would fall back to one broadcast that never counts as running
        const bool lamps = memcmp(msgHandler.getItemFromAddressList(0).address, MessageHandler::emptyAddress, 6) != 0;
        if (emergencyOffDone && lamps && !msgHandler.isWaveRunning() && !msgHandler.isViewActive() &&
            !asleep && !waking && !msgHandler.musicActive()) {
            startEmergencyBreath();
        }
#endif
        msgHandler.tickInactiveTimeout();

        // Clock checkpoint so a reboot restores approximate wall time without the
        // pi. It writes flash, which stalls loop() and with it the 30 Hz music
        // parsing, so it waits until 30 s after the last note.
        bool musicActive = msgHandler.getLastMidiTime() > 0 &&
                           millis() - msgHandler.getLastMidiTime() < 30000;
        static unsigned long lastClockSave = 0;
        if (!musicActive && millis() - lastClockSave > 300000UL) {
            lastClockSave = millis();
            time_t nowSecs;
            time(&nowSecs);
            if (nowSecs > 1700000000) prefs.putLong64("clock", (int64_t)nowSecs);
        }

        // One line every 5 s. Each board goes out when it changes
        // (serialEmitBoard), and repeating all of them here was most of the
        // traffic without telling the pi anything new.
        {
            int active = 0;
            for (int i = 0; i < NUM_DEVICES; i++) {
                client_address a = msgHandler.getItemFromAddressList(i);
                if (memcmp(a.address, MessageHandler::emptyAddress, 6) == 0) break;
                if (a.active == ACTIVE) active++;
            }
            JsonDocument r;
            r["event"]        = "status";
            r["boards"]       = msgHandler.getNumDevices();
            r["active"]       = active;
            r["animating"]    = msgHandler.isAnimationLoopRunning();
            r["animation"]    = animationTypeName(msgHandler.getLastAnimationType());
            r["heap"]         = ESP.getFreeHeap();
            r["minHeap"]      = ESP.getMinFreeHeap();
            r["uptime"]       = millis() / 1000;
            r["speakerDelay"] = msgHandler.getSpeakerDelayUs();
            r["soundSpeed"]   = msgHandler.getSoundSpeed();
            r["dropped"]      = serialDroppedLines();
            // s since the last singing, MIDI or headband frame, -1 for none; while it
            // is under 2 the music holds every other animation back
            const unsigned long long lastMusic = msgHandler.getLastMidiTime();
            r["music"]        = lastMusic > 0 ? (long)((millis() - lastMusic) / 1000) : -1;
            serialSendDoc(r);
        }

        if (millis() - msgHandler.getLastMidiTime() > MIDI_IDLE_ANIMATION_MS && msgHandler.getLastMidiTime() > 0) {
            resumeAfterMusic("Nothing played for 5 minutes");
        }
    }

    // "Wake Now" override expires on its own once we're past the scheduled sleep
    // window (the schedule would wake them then anyway) — so tomorrow's sleep is normal
    if (!msgHandler.isInSleepPhase()) sleepScheduleOverride = false;

    if (msgHandler.isInSleepPhase() && !sleepScheduleOverride && !manualMode &&
        sleepBroadcastTaskHandle == NULL && sleepUntilTaskHandle == NULL) {
        xTaskCreatePinnedToCore(sleepBroadcastTask, "sleepBroadcast", 4096, NULL, 1, &sleepBroadcastTaskHandle, 1);
    }
}
