#ifndef MESSAGEHANDLER_H
#define MESSAGEHANDLER_H
#include <Arduino.h>
#include <esp_now.h>
#include <LedHandler.h>
#include "LittleFS.h"
#include <MyDefines.h>
#include <Version.h>
#include <time.h>
class MessageHandler
{
public:
    static constexpr uint8_t emptyAddress[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    uint8_t OTAUpdateAddress[6] = {0x00, 0x00, 0x00, 0x00, 0x00, 0x00};
    char _otaUrl[64] = {};   // set via serial "set_ota_url" from Pi
    // The network the pi is actually on, told to us over serial. Empty until it
    // says so, in which case the client falls back to its compiled-in SSID.
    char _otaSsid[33] = {};
    char _otaPassword[64] = {};
    bool isOTAUpdating = false;
    bool testMode = false;
    bool nextOTAAddress = false;
    bool requestingOTAUpdate = false;
    bool calibrationTest = false;
    int otaUpdateAddressId = -1;
    bool hasClapHappened = false;
    uint8_t pendingBroadcastCommand = 0;
    unsigned long pendingBroadcastExpiry = 0;
    

    //singleton
    static MessageHandler& getInstance() {
        static MessageHandler instance; // Guaranteed to be destroyed and instantiated on first use
        return instance;
    }
    void setup(LedHandler &globalHandleLed);
    //base messaging functions
    static void onDataSent(const uint8_t *mac_addr, esp_now_send_status_t status);
    static void onDataRecv(const esp_now_recv_info *mac, const uint8_t *incomingData, int len);
    void pushToRecvQueue(const esp_now_recv_info *mac, const uint8_t *incomingData, int len);
    void pushToSendQueue(message_data& msg, TickType_t wait = pdMS_TO_TICKS(200));
    Version version;


    //getters and setters
    int getCurrentTimerIndex();
    void setCurrentTimerIndex(int index);
    void setTimerSet(bool set);
    bool getTimerSet();
    void setSettingTimer(bool set);
    bool getSettingTimer();
    void setSettingClapSync(bool set);
    bool getSettingClapSync();
    void logRxCounts();    // one line: what has actually arrived, by type
    bool batteryTooLow();  // a *valid* low reading, not a failed measurement
    void setAddressAnnounced(bool set);
    bool getAddressAnnounced();
    client_address getItemFromAddressList(int index);
    void setItemFromAddressList(int index, client_address item);
    int addOrGetAddressId(uint8_t * address);
    int getLastDelay();
    void setLastDelay(int delay);
    unsigned long long getLastReceiveTime();
    void setLastReceiveTime(unsigned long long time);
    void setTimeOffset(long long offsetAvg);
    long long getTimeOffset();
    bool getTimerReset();
    void setTimerReset(bool set);
    void setLastTimerCounter();
    int getLastTimerCounter();
    int incrementTimerCounter();
    int getTimerCounter();
    void setTimerCounter(int counter);
    void setUnavailable(int index);
    void setAvailable(int index);
    activeStatus getActiveStatus(int index);
    float getBatteryPercentage();
    float measureBatteryVoltage();  // slow and careful, for boot
    static float batteryPercentageFromVoltage(float voltage);
    void setNumDevices(int num);
    int getNumDevices();
    void recordTimeOfDayBeforeSleep();
    void setTimeOfDayAfterSleep(unsigned long long sleepDurationMicros);
    message_data retrieveCommand(uint8_t * address);
    void setCommand(message_data command, uint8_t * address);
    void setAddressListInactive();
    bool removeDeviceAt(int index);
    void removeAllDevices();
    message_midi_params getMidiParams();
    void setMidiParams(int minVal, int maxVal, int minSat, int maxSat, int hue, int saturation, int rangeMin, int rangeMax, float rmsMin, float rmsMax, int mode, int distance, bool distanceSwitch, int distanceMode, int distanceEdge);
    message_darkroom_params getDarkroomParams();
    void setDarkroomParams(int strobeMin, int strobeMax, int redlightMin, int redlightMax, int candlelightMin, int candlelightMax, bool redLightEnabled, bool candleLightEnabled);
    bool getCalibrationTest();
    void setCalibrationTest(bool test);
    message_data createClapMessage(bool isHost = false);
    message_data createConfigMessage(int boardId);
    float getMaxDistanceFromCenter();
    message_data createUpdateVersionMessage(Version version);
    message_data createCommandMessage(int commandType, bool isBroadcast = false);
    message_data createStatusMessage();
    message_data createMidiParamsMessage(message_midi_params params);
    

    void setBoardPosition(int boardId, float xPos, float yPos);
    void setClap(float xPos, float yPos);
    int getClapIndex();
    bool getBatteryLow();
    void setBatteryLow(bool low);


    clap_table getClap(int index);
    void setIsOTAUpdating(bool isUpdating);
    bool getIsOTAUpdating();
    void setOTAUpdateAddressId(int id);
    int getOTAUpdateAddressId();
    void setRequestingOTAUpdate(bool request);
    bool getRequestingOTAUpdate();
    void setNextOTAAddress(bool next);
    bool getNextOTAAddress();
    unsigned long long getLastClapTime();
    void setLastClapTime(unsigned long long time);
    void setSleepTime(int hours, int minutes, int seconds);
    void setWakeupTime(int hours, int minutes, int seconds);
    void setHasClapHappened(bool hasClapHappened);
    bool getHasClapHappened();
    // chirp mode: listen for the chirp burst instead of a hand clap
    void setChirpMode(bool mode) { chirpMode = mode; }
    bool getChirpMode() { return chirpMode; }
    void setClapDeviceDelay(int delay);
    int getClapDeviceDelay();
    // the speaker's own delay (boombox, DAC), measured with a latency test
    void setSpeakerDelayUs(int32_t us) { speakerDelayUs = us; }
    int32_t getSpeakerDelayUs() { return speakerDelayUs; }
    // m/s, from the air temperature the pi was given
    void setSoundSpeed(float mps) { soundSpeed = mps; }
    float getSoundSpeed() { return soundSpeed; }
    unsigned long long getLastMidiTime();
    void setLastMidiTime(unsigned long long timeStamp);
    unsigned long getSleepTime();
    bool isInSleepPhase();

    unsigned long getSleepDuration();
    bool isSleepSet();
    unsigned long getAdminPresent();
    void setAdminPresent(unsigned long time);
    //tasks
    void startTimerSyncTask();
    void startBatterySyncTask();
    void startWiFiToggleTask();
    void startAllTimerSyncTask();
    void startFastResyncTask();
    bool isFastResyncRunning() { return fastResyncHandle != nullptr; }
    bool isAllTimerSyncRunning() { return allTimerSyncHandle != nullptr; }
    void startBroadcastSettleTask();
    void runBroadcastSettle();
    void startClapTask();
    void startMicTestTask();
    void runMicTest();
    static void runMicTestWrapper(void *pvParameters);
    void startOTAUpdateTask();
    bool sendOtaRequest(int boardId);
    void setOtaUrl(const char* url);
    void setOtaWifi(const char* ssid, const char* password);
    void runOtaUpdate(const char* ssid, const char* password, const char* url);
    void startCalculatePositionsTask();
    void startAnnounceAddressTask();
    void startClapSyncTask();
    void startAnimationLoopTask();
    void stopAnimationLoop();
    // Restart the idle loop unless it was switched off. Sync/sleep/wake all stop
    // it and put it back afterwards. It plays the drift, the default whenever
    // nothing else has the lamps, so a reboot brings it back on its own.
    void resumeAnimationLoop() { if (animationLoopEnabled) startAnimationLoopTask(); }
    void setAnimationLoopEnabled(bool on) { animationLoopEnabled = on; }
    // non-blocking: ask the loop to end without waiting for it (hot MIDI path)
    void requestAnimationLoopStop() { if (animationLoopHandle != nullptr) animationLoopStop = true; }
    bool isAnimationLoopRunning() { return animationLoopHandle != nullptr; }
    void setDriftParams(const animation_drift& params);
    animation_drift getDriftParams();
    void startDrift();
    animationEnum getLastAnimationType() { return lastAnimationType; }
    void startDarkroomTask();
    void stopDarkroomTask();
    bool musicActive();
    void musicTakeover();
    static constexpr unsigned long MUSIC_HOLD_MS = 2000;
    void handleSleepWakeup(message_data incomingData);
    void handleReceive();
    void handleSend();
    void runAnnounceAddress();
    void runTimerSync();
    bool runTimerSyncAt(int index);
    void runFastResyncAll();
    bool runClapDeviceTimerSync();
    void servicePendingAnnounce();
    void startChirpBurstTask(int commandType, int slot, float xPos, float yPos, bool isDistance, int testBoard = -1,
                             const int* boards = nullptr, int boardCount = 0);
    void recalibrateDistances(const int* boards, int count);
    void setBoardDistance(int boardId, float distance);
    int startWave(const message_animation& anim, float usPerMetre, bool unmeasuredToo,
                  unsigned long long periodUs = 0, unsigned long long offAfterUs = 0);
    int sendDistanceWave(float speed, int duration, int brightness);
    void sendBreath(message_animation anim, int waveEveryMs = 0);
    void sendReach(int value);
    void stopWave();
    bool isWaveRunning();
    void showDistanceView(int mode, float lo, float hi, int bands, int palette, float radius,
                          int brightness, int seconds, bool unmeasured, bool fresh);
    bool isViewActive();
    void startLatencyBurst(int boardId);
    int acquireTxSlot(const uint8_t *mac);
    void releaseTxSlot(int slot);
    void recordTxDelay(const uint8_t *mac);
    void runBatterySync();
    void toggleWiFiTask();
    void runClapTask();
    float detectChirp(int audioPin, const float* tmpl, float tmplEnergy,
                      unsigned long long& recordStart, float& peakCorr);
    void runOTAUpdateTask();
    void runCalculatePositionsTask();
    void runClapSync();
    void runAnimationLoop();
    void runDarkroomTask();
    int addPeer(uint8_t * address);
    bool addressAnnounced = false;
    volatile bool staggerAnnounce = false; // set by CMD_REANNOUNCE, consumed by the announce task
    void sendAnimation(message_animation animationMessage, int addressId, TickType_t queueWait = pdMS_TO_TICKS(200));
    //helpers

    void printAllAddresses();
    String stringAddress(const uint8_t * mac_addr, bool debug);
    void stringAllAddresses();
    void removePeer(uint8_t * address); 
    unsigned long long timeDiffAbs(unsigned long long a, unsigned long long b);
    void sendSystemStatus();
    void turnWifiOn();
    void turnWifiOff();
    float convertMicrosToMeters(unsigned long long timeInMicros);
    void continueCalibration(float xPos, float yPos);
    void endCalibration();
    void startCalibrationMaster();
    void startCalibrationClient();
    void cancelCalibration();
    void resetCalibration();
    void continueDistanceCalibration();
    void endDistanceCalibration();
    void chirpAtPosition(float xPos, float yPos);
    void beginBurst(int slot, float xPos, float yPos, bool isDistance);
    void runBurstBatches(int commandType);
    bool runBurstBatch(int commandType, const int* ids, int boardCount);
    void finishBurst();
    void sendDistances();
    void emitBurstStatus(const char* status, int chirpsHeard, int boardsMeasured = 0, const char* reason = nullptr);
    void recordChirpEmission(int chirpIndex, unsigned long long emissionTime);
    void clearClapMeasurements();
    void startDistanceCalibrationMaster();
    void startDistanceCalibrationClient();
    void calculateDistances();
    void cancelDistanceCalibration();
    void resetDistanceCalibration();
    void abortDistanceCalibration();
    void testCalibration();
    void sendSleepWakeupMessage(unsigned long long sleepDuration);
    void commandCalibrate(int boardId);
    void resetSystem();
    void broadcastReannounce();
    void broadcastResetClients();
    void resetClient(int index);
    void runResetClients();
    void stopAllAnimations();
    void setTestMode(bool on, float spacingMeters = 1.0f);
    bool getTestMode();
    void sendLogMessage(const char* text);
    void tickInactiveTimeout();
private:
    // Static Constants
    static constexpr uint8_t broadcastAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    uint8_t hostAddress[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    bool hostAddressLearned = false;
    // Whether the sound device's TX delay has actually been measured. Cannot be
    // inferred from clapDeviceDelay: that is delayAverage/2, which rounds to 0
    // for a small delay — the very value used to mean "never measured", so a
    // fast link made the chirp device's timer sync silently skip itself.
    bool clapDelayMeasured = false;
    // millis() of the emitter's last confirmed clock sync. A burst whose emitter
    // has not confirmed since the sync we just ran would stamp its chirps in a
    // stale clock generation, so it is refused rather than measured.
    volatile unsigned long clapDeviceSyncedAt = 0;
    // A board that announces while a sync is in flight used to have its announce
    // thrown away, in two places, so it had to keep announcing and hope to land
    // in a gap. With a failing sync taking two seconds per board the gaps are
    // rare, which is why joining could take minutes. Remember the announce
    // instead and service it the moment the current sync finishes.
    volatile bool pendingAnnounce = false;
    uint8_t pendingAnnounceMac[6] = {0};
    // sleep listen-window stamps, written by onDataRecv (wifi task), read by handleSleepWakeup
    volatile unsigned long lastSleepMsgMillis = 0;
    volatile unsigned long long lastSleepMsgDuration = 0;
    volatile unsigned long lastMasterMsgMillis = 0;
    // emitter's stamp for the chirp currently being recorded, in master time.
    // Stamped in onDataRecv: the clap task blocks the receive task while it records.
    volatile unsigned long long lastChirpEmission = 0;
    // counts emitter announces actually received, so "no stamp" can be told
    // apart from "stamp arrived and was rejected as implausible"
    volatile uint32_t chirpAnnounceCount = 0;
    // Received frames by message type. A per-frame log floods the CDC buffer and
    // drops whatever follows, so the counts are dumped periodically instead —
    // enough to tell "the command never arrived" from "it arrived and was
    // ignored", which a silent client cannot otherwise distinguish.
    volatile uint16_t rxByType[32] = {0};
    // Why timer samples get thrown away. The client needs TIMER_ARRAY_COUNT
    // accepted samples to compute an offset, and all three tests below can fail
    // silently — leaving it on a stale offset while the master marks it synced.
    volatile uint16_t syncAccepted = 0;   // counted toward the 10 needed
    volatile uint16_t syncGapRej   = 0;   // counter sequence broken
    volatile uint16_t syncZeroRej  = 0;   // lastDelay == 0, no measurement from the master
    volatile uint16_t syncSlowRej  = 0;   // lastDelay >= 6000, too slow to trust
    volatile int      syncLastDelay = -1; // most recent value seen on the wire
    volatile int      syncDelayMin = 999999;
    volatile int      syncDelayMax = 0;
    volatile uint32_t syncDelaySum = 0;
    volatile uint16_t syncDelayN   = 0;
    uint8_t clapDeviceAddress[6] = {0x64, 0xe8, 0x33, 0x54, 0x3c, 0x24};
    uint8_t midiDeviceAddress[6] = {0xCC, 0x8D, 0xA2, 0xEC, 0xC6, 0x34};
    uint8_t raspiDeviceAddress[6] = {0x34, 0x85, 0x18, 0x8E, 0xF8, 0x50};
    uint8_t logDeviceAddress[6]   = {0x34, 0x85, 0x18, 0x8F, 0xC1, 0x48};
    // Static Members
    static MessageHandler* instance;

    // Member Variables
    struct tm beforeSleepTimeinfo;
    unsigned long long beforeSleepMillis;
    int beforeSleepSecondsOfDay = 0;
    int currentTimerIndex = 0;
    int numDevices = 0;
    animationEnum lastAnimationType = OFF; // last type broadcast via sendAnimation, for status reporting
    unsigned long long lastSendTime = 0;
    int lastDelay = 0;
    unsigned long long msgReceiveTime;
    const uint8_t *incomingData;
    client_address addressList[NUM_CLIENTS];
    message_midi_params midiParams;
    message_darkroom_params darkroomParams;
    SemaphoreHandle_t configMutex, updateOTAMutex;
    volatile bool animationLoopStop = false; // cooperative stop for runAnimationLoop
    // not persisted: Stop keeps the drift off until Animate, or a reboot
    volatile bool animationLoopEnabled = true;
    animation_drift driftParams;
    volatile bool driftChanged = false; // new settings, resent if the drift is on air
    volatile bool driftNow = false;     // sent at once, over whatever plays
    volatile bool darkroomStop = false; // cooperative stop for runDarkroomTask
    TaskHandle_t announceTaskHandle = nullptr, timerSyncHandle = nullptr, allTimerSyncHandle = nullptr, fastResyncHandle = nullptr, batterySyncHandle = nullptr, wifiToggleTask = nullptr, otaUpdateHandle = nullptr, clapTaskHandle = nullptr, calculatePositionsHandle = nullptr, clapSyncHandle = nullptr, handleSendHandle = nullptr, handleReceiveHandle = nullptr, animationLoopHandle = nullptr, darkroomHandle = nullptr, distCalHandle = nullptr, micTestTaskHandle = nullptr, resetClientsHandle = nullptr;
    esp_now_peer_info_t peerInfo;
    esp_now_peer_num_t peerNum;
    QueueHandle_t receiveQueue, sendQueue ;
    LedHandler* ledInstance = nullptr;
    int delays[10];
    int timerCounter = 0;
    int lastTimerCounter = 0;
    int delayAverage = 0;
    int delayCounter = 0;
    bool timerSet = false;
    bool settingTimer = false;
    bool settingClapSync = false;
    bool timerReset = false;
    int lastTimerArrived = 0;
    unsigned long long lastMidiTime = 0;
    long long timeOffset = 0;
    unsigned long long lastReceiveTime = 0;
    const int wifiSleepTime = 60000;
    bool nextCommandReceived = false;
    int currentCommandId = 0;
    int sleepTimeHours = 0;
    int sleepTimeMinutes = 0;
    int sleepTimeSeconds = 0;
    int wakeupTimeHours = 0;
    int wakeupTimeMinutes = 0;
    int wakeupTimeSeconds = 0;
    int clapDeviceDelay = 0;
    volatile int32_t speakerDelayUs = 0;   // subtracted from chirp flight times
    volatile float soundSpeed = 343.0f;     // m/s, 20 °C until the pi says otherwise
    // Per-target TX timing for sync bursts: a burst acquires a slot for its target,
    // onDataSent measures the real send latency, the next packet ships it as lastDelay
    static constexpr int TX_SLOT_COUNT = 8;
    struct tx_slot {
        bool inUse = false;
        uint8_t mac[6] = {0};
        volatile unsigned long long sendTime = 0;
        volatile int lastDelay = 0;
        unsigned long acquiredAt = 0;   // for reclaiming a slot a dead task still holds
    };
    tx_slot txSlots[TX_SLOT_COUNT];
    portMUX_TYPE txSlotsMux = portMUX_INITIALIZER_UNLOCKED;
    bool isBatteryLow = false;
    static constexpr int BATTERY_HISTORY_SIZE = 10;
    float batteryHistory[BATTERY_HISTORY_SIZE] = {-1.0f};
    int batteryHistoryIndex = 0;
    bool batteryHistoryFull = false;
    clap_table clapTable[NUM_CLAPS] = {0};
    unsigned long lastAdminPresent = 0;
    int clapIndex = 0;
    unsigned long long lastClapTime = 0;
    volatile bool chirpMode = false;
    // A burst is CHIRP_BURST_COUNT chirps from one spot. Emission stamp per chirp
    // index, so a client reply that lands after the next chirp is still matched to
    // the chirp it belongs to; the per-client samples are averaged at the end into
    // one distance for that spot, held in clapTable[burstSlot] / distances[burstSlot].
    unsigned long long chirpEmissions[CHIRP_BURST_COUNT] = {0};
#if DEVICE_MODE == MASTER
    float burstSamples[NUM_CLIENTS][CHIRP_BURST_COUNT] = {};
#endif
    volatile bool burstActive = false;
    int burstSlot = 0;
    float burstX = 0.0f, burstY = 0.0f;
    bool burstIsDistance = true;
    // A spot is measured in batches, each synced right before its own burst.
    // Every board hears every burst, only reports from the batch's boards count.
    // The boards a spot measures are every registered one, or only those asked
    // for again (a subset), which leaves everyone else's distance alone.
#if DEVICE_MODE == MASTER
    volatile bool burstListening[NUM_DEVICES] = {};
    int burstIds[NUM_DEVICES] = {};
#endif
    int burstIdCount = 0;
    bool burstSubset = false;
    int burstBatch = 0, burstBatches = 0, burstBoards = 0;
    // >= 0: a latency test burst — only this board listens, nothing is recorded
    int burstTestBoard = -1;
    int burstChirpsHeard = 0, burstBoardsMeasured = 0;
    unsigned long long burstFirstEmission = 0;
    // the board runTimerSyncAt is syncing, and whether it has confirmed — its own
    // state, so a resync never touches the shared index the announce path uses
    volatile int resyncIndex = -1;
    volatile bool resyncConfirmed = false;
    // Constructor and Deleted Functions
    MessageHandler();
    MessageHandler(const MessageHandler&) = delete;
    MessageHandler& operator=(const MessageHandler&) = delete;

    // Static Wrapper Functions
    static void handleReceiveWrapper(void *pvParameters);
    static void runTimerSyncWrapper(void *pvParameters);
    static void announceAddressWrapper(void *pvParameters);
    static void handleSendWrapper(void *pvParameters);
    static void runAllTimerSyncWrapper(void *pvParameters);
    static void runBatterySyncWrapper(void *pvParameters);
    static void runToggleWiFiTaskWrapper(void *pvParameters);
    static void runClapTaskWrapper(void *pvParameters);    
    static void runOTAUpdateTaskWrapper(void *pvParameters);
    static void calculatePositionsTaskWrapper(void *pvParameters);
    static void runClapSyncWrapper(void *pvParameters);
    static void runAnimationLoopWrapper(void *pvParameters);
    static void runDarkroomTaskWrapper(void *pvParameters);
    static void broadcastSettleWrapper(void *pvParameters);
    // Member Functions
    unsigned long long getLastSendTime();
    void setLastSendTime(unsigned long long time);
    void setMsgReceiveTime(unsigned long long time);
    unsigned long long getMsgReceiveTime();
    void handleTimer(message_data incomingData);
    void handleSystemStatus(message_data incomingData);
    void handleAddressStruct();
    bool readStructsFromFile(client_address* data, int count, const char* filename);
    void writeStructsToFile(client_address* data, int count, const char* filename);
    void goToSleep();

};
#endif