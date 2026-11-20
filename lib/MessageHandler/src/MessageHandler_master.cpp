#include "MessageHandler.h"

#if DEVICE_MODE == MASTER
#include "Arduino.h"
#include "esp_now.h"
#include "WiFi.h"
#include <ArduinoJson.h>
#include "freertos/ringbuf.h"

// Every line for the pi goes out through one task on core 1, where Serial.begin()
// put the USB interrupt. A print from a core 0 task raced that interrupt: its
// flush cut the 64-byte packet the interrupt was still filling, and the driver
// dropped the rest — half of all client_clap lines arrived without their middle.
// When the queue is full a whole line is dropped instead, and counted.
static RingbufHandle_t serialOut = nullptr;
static volatile uint32_t serialDropped = 0;
// A dump of every board is three times what the queue holds, and dropping on the
// spot lost a third of it, the closing address_list included. So a line waits for
// room — but only while the writer is getting through: with the pi gone nothing
// drains, and every task that reports something would sit out the wait each time.
static constexpr int SERIAL_SEND_WAIT_MS = 200;
static volatile bool serialStalled = false;

static void serialWriterTask(void*) {
    while (true) {
        size_t len = 0;
        char* line = (char*)xRingbufferReceive(serialOut, &len, portMAX_DELAY);
        if (line == nullptr) continue;
        Serial.write((const uint8_t*)line, len);
        vRingbufferReturnItem(serialOut, line);
    }
}

void serialStart() {
    serialOut = xRingbufferCreate(8192, RINGBUF_TYPE_NOSPLIT);
    xTaskCreatePinnedToCore(serialWriterTask, "serialOut", 4096, nullptr, 3, nullptr, 1);
}

void serialSend(JsonDocument& doc) {
    String out;
    serializeJson(doc, out);
    out += '\n';
    if (serialOut == nullptr) {
        serialDropped++;
        return;
    }
    TickType_t wait = serialStalled ? 0 : pdMS_TO_TICKS(SERIAL_SEND_WAIT_MS);
    if (xRingbufferSend(serialOut, out.c_str(), out.length(), wait) == pdTRUE) {
        serialStalled = false;
    } else {
        serialStalled = true;
        serialDropped++;
    }
}

uint32_t serialDroppedLines() {
    return serialDropped;
}

// A chirp needs 200 ms to travel further than the client's record window reaches,
// anything outside that is a bad correlation or a stale clock, not a distance
static constexpr long long MAX_CHIRP_FLIGHT_US = 200000;
// How far the emitter's idea of master time may be from ours before its chirp
// timestamps are worthless. Mesh latency and the sync's own median are worth a
// couple of ms; anything approaching a second is a stale clock generation.
static constexpr long long EMITTER_SKEW_TOLERANCE_US = 50000;
// how long after the last chirp the burst waits for the final client replies
static constexpr int DIST_CAL_SETTLE_MS = 1500;
// Boards synced per burst. A clock drifts from the moment it is synced — a few
// ppm, 2 cm a minute per ppm — and a sync takes 0.6 s a board, so one burst for
// 100 boards left the first ones a minute stale when the chirps played. In
// batches of at most this many, no board waits more than ~18 s.
static constexpr int CALIBRATION_BATCH_SIZE = 20;
// a tight cluster of measurements must not start rejecting its own members
static constexpr float CHIRP_OUTLIER_FLOOR_M = 0.30f;

static void sortFloats(float* values, int count) {
    for (int i = 1; i < count; i++) {
        float v = values[i];
        int j = i - 1;
        while (j >= 0 && values[j] > v) { values[j + 1] = values[j]; j--; }
        values[j + 1] = v;
    }
}

// Reflections and missed peaks show up as single wild measurements, so keep only
// what sits near the median and average that. Sorts values in place.
static float averageWithoutOutliers(float* values, int count, int& kept) {
    kept = 0;
    if (count <= 0) return 0.0f;
    sortFloats(values, count);
    float median = (count % 2) ? values[count / 2]
                               : 0.5f * (values[count / 2 - 1] + values[count / 2]);

    float deviations[NUM_CLAPS];
    for (int i = 0; i < count; i++) deviations[i] = fabsf(values[i] - median);
    sortFloats(deviations, count);
    float mad = (count % 2) ? deviations[count / 2]
                            : 0.5f * (deviations[count / 2 - 1] + deviations[count / 2]);
    float tolerance = fmaxf(CHIRP_OUTLIER_FLOOR_M, 2.5f * mad);

    float sum = 0;
    for (int i = 0; i < count; i++) {
        if (fabsf(values[i] - median) > tolerance) continue;
        sum += values[i];
        kept++;
    }
    return (kept > 0) ? (sum / kept) : median;
}

static void serialEmitBoard(int id, const client_address& a) {
    JsonDocument doc;
    doc["event"] = "update_board";
    doc["id"]    = id;
    char mac[18];
    snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
        a.address[0], a.address[1], a.address[2],
        a.address[3], a.address[4], a.address[5]);
    doc["address"]           = mac;
    doc["status"]            = (a.active == ACTIVE) ? "active" : "inactive";
    doc["batteryPercentage"] = a.batteryPercentage;
    doc["distance"]          = a.distanceFromCenter;
    doc["xpos"]              = a.xPos;
    doc["ypos"]              = a.yPos;
    doc["lastUpdateTime"]    = (unsigned long)a.lastUpdateTime;
    doc["timerOffset"]       = (long)a.timerOffset;
    doc["delay"]             = a.delay;
    serialSend(doc);
}


void MessageHandler::turnWifiOn() {
    WiFi.mode(WIFI_AP_STA);
    if (esp_now_init() != ESP_OK)
    {
      Serial.println("Error initializing ESP-NOW");
      return;
    }
    esp_now_register_send_cb(onDataSent);
    esp_now_register_recv_cb(onDataRecv);
    addPeer(const_cast<uint8_t*>(hostAddress));
    addPeer(const_cast<uint8_t*>(broadcastAddress));
}


void MessageHandler::handleAddressStruct() {
    if (!readStructsFromFile(addressList, NUM_DEVICES,  "/clientAddress")) {
        ESP_LOGE("FS", "Failed to read client addresses from file");
    }
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) {
            ESP_LOGI("FS", "Loaded %d addresses from file", i);
            break;
        }
        else {
            addressList[i].active = INACTIVE;
            addressList[i].batteryPercentage = 0;
            addressList[i].lastUpdateTime = 0;
        }
    } 
}



void MessageHandler::handleReceive() {
    message_data incomingData;
    while (true) {
        if (xQueueReceive(receiveQueue, &incomingData, pdMS_TO_TICKS(5000)) == pdTRUE) {
            // Set lastMidiTime if animation message of type MIDI is received
            
            
            if (incomingData.messageType == MSG_ADDRESS) {
                if (pendingBroadcastCommand != 0 && millis() < pendingBroadcastExpiry) {
                    message_data pendingMsg = createCommandMessage(pendingBroadcastCommand, false);
                    memcpy(pendingMsg.targetAddress, incomingData.senderAddress, 6);
                    pushToSendQueue(pendingMsg);
                    continue;
                }
                if (pendingBroadcastCommand != 0 && millis() >= pendingBroadcastExpiry) {
                    pendingBroadcastCommand = 0;
                }
                if (memcmp(incomingData.senderAddress, clapDeviceAddress, 6) == 0) {
                    if (clapSyncHandle != NULL) {
                        vTaskDelete(clapSyncHandle);
                        clapSyncHandle = NULL;
                    }
                    startClapSyncTask();
                    continue;
                }
                //ESP_LOGI("MSG", "Received animation message");
                //ESP_LOGI("MSG", "Animation type: %d", incomingData[1]);
                //message_animate *animation = (message_animate *)incomingData;
                //ESP_LOGI("MSG", "Midi note: %d", animation->animationParams.midi.note);
                //ESP_LOGI("MSG", "Midi velocity: %d", animation->animationParams.midi.velocity);
                if (incomingData.payload.address.version != version) {
                    // Note it and carry on. This used to answer with
                    // MSG_UPDATE_VERSION and skip the announce entirely, so a
                    // board on a different build was never synced — it was
                    // expected to update itself instead. With that gone, refusing
                    // to sync it would just strand it. Update deliberately, over
                    // USB or the OTA command.
                    ESP_LOGW("MSG", "Board %02x:%02x:%02x:%02x:%02x:%02x is on %s, master is %s — syncing anyway",
                             incomingData.payload.address.address[0], incomingData.payload.address.address[1],
                             incomingData.payload.address.address[2], incomingData.payload.address.address[3],
                             incomingData.payload.address.address[4], incomingData.payload.address.address[5],
                             incomingData.payload.address.version.toString().c_str(),
                             version.toString().c_str());
                }
                if (!isOTAUpdating) {
                    // A sync is in flight, so this board cannot be synced right
                    // now — but dropping the announce made it re-announce and
                    // race for a gap. Queue it for the end of the current sync.
                    // A chirp burst likewise: a sync started on top of it drops
                    // the batch's own resyncs, the emitter's stamps and the replies.
                    if ((timerSyncHandle != NULL && eTaskGetState(timerSyncHandle) != eDeleted) || distCalHandle != NULL) {
                        if (!pendingAnnounce) {
                            memcpy(pendingAnnounceMac, incomingData.senderAddress, 6);
                            pendingAnnounce = true;
                        }
                        continue;
                    }
                    // Stop animation loop during sync so it doesn't interfere with lastDelay timing
                    stopAnimationLoop();
                    message_address address = (message_address)incomingData.payload.address;
                    int index = addOrGetAddressId(address.address);
                    ESP_LOGI("MSG", "Address from index %d, total %d", index, getNumDevices());
                    setCurrentTimerIndex(index);
                    setAvailable(index);
                    startTimerSyncTask();
                }
            }
            else if (incomingData.messageType == MSG_SOUND_DEVICE) {
                // Visible at CORE_DEBUG_LEVEL=0, unlike ESP_LOG: this is the only
                // way the master learns the emitter's address, and when it silently
                // stops happening every chirp burst is refused for an unconfirmed
                // clock with nothing indicating why.
                {
                    JsonDocument d;
                    d["event"] = "sound_device_seen";
                    char mac[18];
                    snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                             incomingData.senderAddress[0], incomingData.senderAddress[1],
                             incomingData.senderAddress[2], incomingData.senderAddress[3],
                             incomingData.senderAddress[4], incomingData.senderAddress[5]);
                    d["address"] = mac;
                    d["delayMeasured"] = clapDelayMeasured;
                    serialSend(d);
                }
                // clap/chirp device announce, learn its address so either board works
                bool newDevice = memcmp(clapDeviceAddress, incomingData.senderAddress, 6) != 0;
                if (newDevice) {
                    memcpy(clapDeviceAddress, incomingData.senderAddress, 6);
                    setClapDeviceDelay(0);       // measured delay belonged to the previous device
                    clapDelayMeasured = false;
                    LOG_I("MSG", "Learned sound device address %02x:%02x:%02x:%02x:%02x:%02x",
                          clapDeviceAddress[0], clapDeviceAddress[1], clapDeviceAddress[2],
                          clapDeviceAddress[3], clapDeviceAddress[4], clapDeviceAddress[5]);
                }
                // Only sync when there is something to learn. The chirp device now
                // re-announces periodically so a rebooted master can rediscover it,
                // and restarting the delay sync on every announce would kill the
                // in-flight one each time, so it could never finish.
                if (newDevice || !clapDelayMeasured) {
                    if (clapSyncHandle != NULL) {
                        vTaskDelete(clapSyncHandle);
                        clapSyncHandle = NULL;
                    }
                    startClapSyncTask();
                }
            }
            else if (incomingData.messageType == MSG_GOT_TIMER) {
                // Chirp device sends MSG_GOT_TIMER but is not in addressList, remove peer and stop timer, skip addressList writes.
                if (memcmp(incomingData.senderAddress, clapDeviceAddress, 6) == 0) {
                    // Don't just note that a sync happened — check it produced a
                    // correct offset. MSG_GOT_TIMER carries perceivedTime, the
                    // emitter's own idea of master time, so comparing it against
                    // our actual clock catches an offset belonging to a previous
                    // master generation. Acknowledging without checking let a
                    // burst run with stamps a whole uptime out, which reads as
                    // tens of metres and is discarded downstream.
                    long long skew = (long long)esp_timer_get_time()
                                   - (long long)incomingData.payload.gotTimer.perceivedTime;
                    if (skew < 0) skew = -skew;
                    bool accepted = (skew < EMITTER_SKEW_TOLERANCE_US);
                    if (accepted) clapDeviceSyncedAt = millis();
                    // As a JSON event, not a log: the master runs at
                    // CORE_DEBUG_LEVEL=0, so ESP_LOG says nothing and LOG_I only
                    // goes over the mesh. Reporting the verdict without the
                    // number it was based on is what made this opaque.
                    {
                        JsonDocument d;
                        d["event"]    = "emitter_clock";
                        d["skewUs"]   = (long long)skew;
                        d["accepted"] = accepted;
                        d["toleranceUs"] = (long long)EMITTER_SKEW_TOLERANCE_US;
                        d["offset"]   = (long long)incomingData.payload.gotTimer.offset;
                        d["delayAvg"] = incomingData.payload.gotTimer.delayAverage;
                        serialSend(d);
                    }
                    removePeer(clapDeviceAddress);
                    setSettingTimer(false);
                    continue;
                }
                // a resync keeps its own target: match its confirmation by sender,
                // never through the shared index — and resume no animation loop
                // here, since a calibration resyncs between its bursts
                int r = resyncIndex;
                if (r >= 0 && memcmp(incomingData.senderAddress, addressList[r].address, 6) == 0) {
                    addressList[r].batteryPercentage = incomingData.payload.gotTimer.batteryPercentage;
                    addressList[r].delay = incomingData.payload.gotTimer.delayAverage;
                    long long resyncOffset = incomingData.payload.gotTimer.offset;
                    addressList[r].timerOffset = (int32_t)constrain(resyncOffset, (long long)INT32_MIN, (long long)INT32_MAX);
                    addressList[r].active = ACTIVE;
                    addressList[r].lastUpdateTime = millis();
                    resyncConfirmed = true;
                    serialEmitBoard(r, addressList[r]);
                    continue;
                }
                int timerIndex = getCurrentTimerIndex();
                if (timerIndex < 0 || timerIndex >= NUM_DEVICES) {
                    // late/stale MSG_GOT_TIMER — the sync it belongs to already finished
                    // (currentTimerIndex reset to -1) or never validly started. addressList
                    // has no slot -1; indexing it was corrupting adjacent members.
                    ESP_LOGW("MSG", "MSG_GOT_TIMER with no active sync target (index %d), dropping", timerIndex);
                    continue;
                }
                //vTaskDelete(timerSyncHandle);
                removePeer(addressList[timerIndex].address);
                //timerSyncHandle = NULL;
                LOG_I("SYNC", "board %d answered the timer burst — offset %lld, delay avg %d",
                         timerIndex, (long long)incomingData.payload.gotTimer.offset,
                         incomingData.payload.gotTimer.delayAverage);
                addressList[timerIndex].active = ACTIVE;
                addressList[timerIndex].batteryPercentage = incomingData.payload.gotTimer.batteryPercentage;
                addressList[timerIndex].lastUpdateTime = millis();
                addressList[timerIndex].delay = incomingData.payload.gotTimer.delayAverage;
                // saturate: int32 display field overflows when uptimes differ >~35min
                long long gotOffset = incomingData.payload.gotTimer.offset;
                addressList[timerIndex].timerOffset = (int32_t)constrain(gotOffset, (long long)INT32_MIN, (long long)INT32_MAX);
                unsigned long long now = micros();
                setCurrentTimerIndex(-1);
                setSettingTimer(false);
                writeStructsToFile(addressList, NUM_DEVICES, "/clientAddress");
                sendSystemStatus();
                serialEmitBoard(timerIndex, addressList[timerIndex]);
                // a board that announced may have rebooted and lost its distance
                // and midi params, both only ever sent once, so hand them over again
                message_data configMessage = createConfigMessage(timerIndex);
                pushToSendQueue(configMessage);
                message_data midiParamsMessage = createMidiParamsMessage(getMidiParams());
                memcpy(midiParamsMessage.targetAddress, addressList[timerIndex].address, 6);
                pushToSendQueue(midiParamsMessage);
                resumeAnimationLoop();
            }
            else if (incomingData.messageType == MSG_STATUS) {
                for (int i = 0; i < NUM_DEVICES; i++) {
                    if (memcmp(addressList[i].address, incomingData.senderAddress, 6) == 0) {
                        addressList[i].batteryPercentage = incomingData.payload.status.batteryPercentage;
                        addressList[i].lastUpdateTime = millis();
                        
                        serialEmitBoard(i, addressList[i]);
                        break;
                    }
                }

                //writeStructsToFile(addressList, NUM_DEVICES, "/clientAddress");
            }
            else if (incomingData.messageType == MSG_ANIMATION &&
                     (incomingData.payload.animation.animationType == MIDI ||
                      incomingData.payload.animation.animationType == BACKGROUND_SHIMMER)) {
                musicTakeover();
                lastMidiTime = millis();
            }

            // Doesn't need to be sent so nothing will happen right now
            // #BATSAVE
            /*
            else if (incomingData.messageType == MSG_ASK_COMMAND) {
                retrieveCommand(incomingData.senderAddress);
            }*/

            else if (incomingData.messageType == MSG_CLAP) {
                const message_clap clap = incomingData.payload.clap;
                // a batched spot owns MSG_CLAP from first batch to last — a reply
                // landing between batches must not fall through to the clap path
                bool burst = burstActive || burstBatches > 0;
                // during a burst the chirp index picks the slot, so a reply that
                // arrives after the next chirp is still counted correctly
                int slot = burst ? (int)clap.chirpIndex : getClapIndex();
                if (slot < 0 || slot >= (burst ? CHIRP_BURST_COUNT : NUM_CLAPS)) {
                    ESP_LOGW("MSG", "MSG_CLAP with out of range chirp index %d, dropping", slot);
                    continue;
                }
                if (memcmp(incomingData.senderAddress, clapDeviceAddress, 6) == 0) {
                    if (!clap.clapHappened) continue; // nothing emitted, no timestamp to keep
                    // sound devices send their emission timestamp in master time,
                    // 0 means old firmware or unsynced device
                    unsigned long long emission = (clap.clapTime != 0)
                                                  ? clap.clapTime
                                                  : (micros() - getClapDeviceDelay());
                    setLastClapTime(emission);
                    if (burst) recordChirpEmission(slot, emission);
                    {
                        JsonDocument doc;
                        doc["event"]    = "calibration_status";
                        doc["status"]   = 3;
                        doc["clapId"]   = slot;
                        doc["clapTime"] = emission;
                        serialSend(doc);
                    }
                    if (burst) emitBurstStatus("running", slot + 1);

                }
                else {
                    if (!clap.clapHappened) continue; // client heard nothing this round
                    unsigned long long emission = burst ? chirpEmissions[slot] : getLastClapTime();
                    if (emission == 0) continue;      // no emission stamp for this slot
                    long long flightTime = (long long)clap.clapTime - (long long)emission;
                    if (flightTime <= 0 || flightTime > MAX_CHIRP_FLIGHT_US) {
                        ESP_LOGW("MSG", "Chirp %d: implausible flight time %lld us, dropping", slot, flightTime);
                        continue;
                    }
                    // the speaker's own delay is in every chirp's flight time; a
                    // latency test is there to measure it, so it keeps it
                    if (burst && burstTestBoard < 0) {
                        flightTime -= speakerDelayUs;
                        if (flightTime < 0) flightTime = 0;
                    }
                    for (int i = 0; i < NUM_DEVICES; i++) {
                        if (memcmp(addressList[i].address, incomingData.senderAddress, 6) == 0) {
                            // every board hears every batch's burst, but only the
                            // batch just synced has a clock fresh enough to keep
                            if (burst && !burstListening[i]) break;
                            // during a burst this is one of ten samples for the same spot,
                            // it only becomes a distance once the burst is averaged
                            float meters = convertMicrosToMeters((unsigned long long)flightTime);
                            if (burst) {
                                burstSamples[i][slot] = meters;
                            } else {
                                addressList[i].distances[slot] = meters;
                            }
                            {
                                JsonDocument doc;
                                doc["event"]        = "client_clap";
                                doc["clapId"]       = slot;
                                doc["boardId"]      = i;
                                doc["clapDistance"] = meters;
                                serialSend(doc);
                            }

                            break;
                        }
                    }
                }

            }

            else if (incomingData.messageType == MSG_MIC_TEST) {
                const message_mic_test &m = incomingData.payload.micTest;
                for (int i = 0; i < NUM_DEVICES; i++) {
                    if (memcmp(addressList[i].address, incomingData.senderAddress, 6) != 0) continue;
                    // a flat line means nothing reached the ADC at all; a mean
                    // pinned to a rail means the bias network, not the mic
                    const char *verdict = "ok";
                    if (m.maxLevel == m.minLevel)            verdict = "flat — no signal at all";
                    else if (m.meanLevel < 100)              verdict = "pinned low";
                    else if (m.meanLevel > 3995)             verdict = "pinned high";
                    else if (m.rms < 2)                      verdict = "silent — mic or bias";
                    JsonDocument doc;
                    doc["event"]   = "mic_test";
                    doc["boardId"] = i;
                    doc["min"]     = m.minLevel;
                    doc["max"]     = m.maxLevel;
                    doc["mean"]    = m.meanLevel;
                    doc["rms"]     = m.rms;
                    doc["verdict"] = verdict;
                    serialSend(doc);
                    break;
                }
            }

            else if (incomingData.messageType == MSG_HEALTH) {
                const message_health &h = incomingData.payload.health;
                for (int i = 0; i < NUM_DEVICES; i++) {
                    if (memcmp(addressList[i].address, incomingData.senderAddress, 6) != 0) continue;
                    // answering at all is proof of life, so the board counts as
                    // active again even if it had timed out into INACTIVE
                    addressList[i].batteryPercentage = h.batteryPercentage;
                    addressList[i].lastUpdateTime = millis();
                    addressList[i].active = ACTIVE;
                    JsonDocument doc;
                    doc["event"]             = "client_health";
                    doc["boardId"]           = i;
                    doc["reportedId"]        = h.addressId;
                    doc["batteryPercentage"] = h.batteryPercentage;
                    doc["freeHeap"]          = h.freeHeap;
                    doc["minFreeHeap"]       = h.minFreeHeap;
                    doc["uptimeS"]           = h.uptimeS;
                    doc["rssi"]              = h.rssi;
                    doc["resetReason"]       = h.resetReason;
                    doc["version"]           = h.version;
                    serialSend(doc);
                    // same board object the dashboard cards already listen for,
                    // so a health reply refreshes the card without a second path
                    serialEmitBoard(i, addressList[i]);
                    break;
                }
            }

            else if (incomingData.messageType == MSG_SYSTEM_STATUS) {
            }

            else if (incomingData.messageType == MSG_COMMAND && incomingData.payload.command.commandType == CMD_ASK_ADMIN_PRESENT) {

                if (getAdminPresent() + 60000 > millis()) {
                    message_data commandMessage = createCommandMessage(CMD_SET_ADMIN_PRESENT);
                    memcpy(commandMessage.targetAddress, incomingData.senderAddress, 6);
                    pushToSendQueue(commandMessage);
                }
                else {
                    message_data commandMessage = createCommandMessage(CMD_SET_ADMIN_NOT_PRESENT);
                    memcpy(commandMessage.targetAddress, incomingData.senderAddress, 6);
                    pushToSendQueue(commandMessage);
                }

             }
            else if (incomingData.messageType == MSG_TIMER_RESPONSE) {
                int64_t masterNow = (int64_t)esp_timer_get_time();
                for (int i = 0; i < NUM_DEVICES; i++) {
                    if (memcmp(addressList[i].address, incomingData.senderAddress, 6) == 0) {
                        int64_t sendTime = (int64_t)addressList[i].timerQuerySendTime;
                        addressList[i].timerQuerySendTime = 0; // consumed, one measurement per query
                        if (sendTime == 0) break;
                        int64_t rtt = masterNow - sendTime;
                        if (rtt <= 0 || rtt > 500000) break;  // stale pairing, not a measurement
                        int64_t delta = masterNow - (incomingData.payload.timerResponse.estimatedMasterTime + rtt / 2);
                        if (delta < 0) delta = -delta;
                        JsonDocument doc;
                        doc["event"]   = "timer_test_result";
                        doc["boardId"] = incomingData.payload.timerResponse.addressId;
                        doc["deltaUs"] = (long long)delta;
                        doc["rttUs"]   = (long long)rtt;
                        serialSend(doc);
                        break;
                    }
                }
            }
            else {
                ESP_LOGI("MSG", "Unknown message type  %d received", incomingData.messageType);
            }
        }
    }
}

// The unicast handleSend is waiting on; onDataSent clears it on the ack, or when
// the last retry failed.
static volatile bool unicastPending = false;
static volatile bool unicastAcked = false;
static uint8_t unicastPendingMac[6];

static void emitUnacked(const uint8_t* mac, int messageType, int boardId) {
    JsonDocument doc;
    doc["event"]   = "unacked";
    doc["boardId"] = boardId;
    doc["msg"]     = messageType;
    char m[18];
    snprintf(m, sizeof(m), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    doc["address"] = m;
    serialSend(doc);
}

void MessageHandler::handleSend() {
    message_data messageData;
    while(true) {
        if (xQueueReceive(sendQueue, &messageData, portMAX_DELAY) == pdTRUE) {
            // the music has the lamps: an animation queued before it started, or
            // sent while it lasts, would take them back off the voice
            if (messageData.messageType == MSG_ANIMATION && musicActive()) {
                animationEnum t = messageData.payload.animation.animationType;
                const bool toAll = memcmp(messageData.targetAddress, broadcastAddress, 6) == 0;
                // an OFF to one board is a wave ending its breath, not a Stop
                if (!(t == OFF && toAll) && t != MIDI && t != BACKGROUND_SHIMMER) continue;
            }
            const bool unicast = memcmp(messageData.targetAddress, broadcastAddress, 6) != 0;
            if (unicast) {
                addPeer(messageData.targetAddress);
                memcpy(unicastPendingMac, messageData.targetAddress, 6);
                unicastAcked = false;
                unicastPending = true;
            }
            WiFi.macAddress(messageData.senderAddress);
            // the credentials do not fit the compat size
            const size_t len = (messageData.messageType == MSG_LOG || messageData.messageType == MSG_OTA_REQUEST)
                ? sizeof(messageData) : ESPNOW_CLIENT_COMPAT_SIZE;
            // A breath or wave starting board by board sends a hundred unicasts at
            // once: the radio's queue filled and the rest went nowhere without a
            // word. Each now waits for room, and for its ack before the next.
            esp_err_t r = esp_now_send(messageData.targetAddress, (uint8_t *) &messageData, len);
            for (int tries = 0; r == ESP_ERR_ESPNOW_NO_MEM && tries < 20; tries++) {
                vTaskDelay(pdMS_TO_TICKS(5));
                r = esp_now_send(messageData.targetAddress, (uint8_t *) &messageData, len);
            }
            if (unicast) {
                for (int i = 0; i < 50 && unicastPending && r == ESP_OK; i++) {
                    vTaskDelay(pdMS_TO_TICKS(1));
                }
                unicastPending = false;
                if (!unicastAcked && (messageData.messageType == MSG_ANIMATION || messageData.messageType == MSG_CONFIG_DATA)) {
                    int boardId = -1;
                    for (int i = 0; i < NUM_DEVICES; i++) {
                        if (memcmp(addressList[i].address, messageData.targetAddress, 6) == 0) { boardId = i; break; }
                    }
                    // once a minute a board: a breath in waves asks a sleeping one every few seconds
                    static unsigned long lastUnacked[NUM_DEVICES] = {};
                    if (boardId < 0 || lastUnacked[boardId] == 0 || millis() - lastUnacked[boardId] > 60000) {
                        if (boardId >= 0) lastUnacked[boardId] = millis() | 1;
                        emitUnacked(messageData.targetAddress, messageData.messageType, boardId);
                    }
                }
                removePeer(messageData.targetAddress);
            }
        }
    }
}

void MessageHandler::onDataSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
    MessageHandler& instance = getInstance();
    if (unicastPending && memcmp(mac_addr, unicastPendingMac, 6) == 0) {
        unicastAcked = status == ESP_NOW_SEND_SUCCESS;
        unicastPending = false;
    }
    if (status == ESP_NOW_SEND_SUCCESS) {
        instance.recordTxDelay(mac_addr);
        if (instance.getSettingTimer() == true) {
            instance.setTimerReset(false);
            instance.setLastTimerCounter();
            if (memcmp(mac_addr, instance.getItemFromAddressList(instance.getCurrentTimerIndex()).address, 6) == 0) {
                instance.setLastDelay(esp_timer_get_time() - instance.getLastSendTime());   
            }
            else {
            }
        }
        else if (instance.getSettingClapSync() == true) {
            int lastDelay = esp_timer_get_time() - instance.getLastSendTime();
            instance.setLastDelay(lastDelay);
        }
        else if (instance.getRequestingOTAUpdate() == true) {
            instance.setRequestingOTAUpdate(false);
            ESP_LOGI("MSG", "Requesting OTA update sent to %02x:%02x:%02x:%02x:%02x:%02x", mac_addr[0], mac_addr[1], mac_addr[2], mac_addr[3], mac_addr[4], mac_addr[5]);
        }
    }
    else {
        if (instance.getRequestingOTAUpdate() == true) {
            instance.setRequestingOTAUpdate(false);
            ESP_LOGI("MSG", "Requesting OTA update failed");
            ESP_LOGI("MSG", "Address id cannot be reached: %d", instance.getOTAUpdateAddressId());
            instance.setNextOTAAddress(true);
        }
    }
}

void MessageHandler::onDataRecv(const esp_now_recv_info * mac, const uint8_t *incomingData, int len) {
    MessageHandler& instance = getInstance();
    unsigned long long now = micros();

    // During timer sync, only accept MSG_GOT_TIMER from the device being synced
    bool syncActive = (instance.allTimerSyncHandle != NULL) ||
                      (instance.timerSyncHandle != NULL && eTaskGetState(instance.timerSyncHandle) != eDeleted);
    if (syncActive && instance.getNumDevices() > 0) {
        // Remember an announce rather than losing it. Just the MAC here: the
        // address-list lookup and the sync it triggers belong on a task, not in
        // this callback.
        if (incomingData[0] == MSG_ADDRESS && !instance.pendingAnnounce) {
            memcpy(instance.pendingAnnounceMac, mac->src_addr, 6);
            instance.pendingAnnounce = true;
        }
        // The sound device's MSG_SOUND_DEVICE is dropped here like everything
        // else, on purpose: its handler starts the emitter's delay and clock
        // sync, which must not run on top of this one. It announces every 2 s
        // until engaged and every 10 s after, so it lands between syncs.
        if (incomingData[0] != MSG_GOT_TIMER) return;
        int syncIndex = instance.getCurrentTimerIndex();
        if (syncIndex < 0 || memcmp(mac->src_addr, instance.addressList[syncIndex].address, 6) != 0) return;
    }

    // Drop MSG_ADDRESS if queue is backing up, clients re-announce every second
    if (incomingData[0] == MSG_ADDRESS && uxQueueMessagesWaiting(instance.receiveQueue) > 10) return;

    ESP_LOGD("MSG", "Recv type %d from %02x:%02x:%02x:%02x:%02x:%02x",
        incomingData[0],
        mac->src_addr[0], mac->src_addr[1], mac->src_addr[2],
        mac->src_addr[3], mac->src_addr[4], mac->src_addr[5]);

    // Stamp the sender from the radio, for everything. senderAddress is only
    // whatever the sender remembered to fill in, and several senders fill it
    // from a cached MAC that can be all zeros — the sound device's announce and
    // its MSG_GOT_TIMER both arrive that way. The master compared those zeros
    // against clapDeviceAddress, never matched, and so never learned the
    // emitter's address, never measured its delay, never confirmed its clock,
    // and refused every chirp burst. src_addr cannot be wrong, and the client
    // and chirp device already do exactly this on their own receive paths.
    message_data localData;
    memset(&localData, 0, sizeof(localData));
    memcpy(&localData, incomingData, len);
    memcpy(localData.senderAddress, mac->src_addr, 6);

    // MSG_GOT_TIMER and MSG_CLAP carry timing that only the receiver can stamp
    if (incomingData[0] == MSG_GOT_TIMER || incomingData[0] == MSG_CLAP) {
        localData.msgReceiveTime = now;
    }
    // and the link quality of a health reply is likewise only knowable here
    if (incomingData[0] == MSG_HEALTH && mac->rx_ctrl) {
        localData.payload.health.rssi = (int8_t)mac->rx_ctrl->rssi;
    }
    instance.pushToRecvQueue(mac, (uint8_t*)&localData, sizeof(message_data));
}



void MessageHandler::tickInactiveTimeout() {
    static constexpr unsigned long INACTIVE_TIMEOUT_MS = 25UL * 60UL * 1000UL; // 25 minutes
    unsigned long now = millis();
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) break;
        if (addressList[i].active == ACTIVE &&
            addressList[i].lastUpdateTime > 0 &&
            now - addressList[i].lastUpdateTime > INACTIVE_TIMEOUT_MS) {
            addressList[i].active = INACTIVE;
            ESP_LOGW("MSG", "Device %d timed out after 25 min, marking inactive", i);
            serialEmitBoard(i, addressList[i]);
        }
    }
}

void MessageHandler::sendSystemStatus() {
    message_system_status systemStatus;
    systemStatus.numDevices = getNumDevices();
    message_data message;
    message.messageType = MSG_SYSTEM_STATUS;
    memcpy(&message.payload, &systemStatus, sizeof(systemStatus));
    memcpy(&message.targetAddress, broadcastAddress, sizeof(broadcastAddress));
    pushToSendQueue(message);
}

void MessageHandler::sendAnimation(message_animation animationMessage, int addressId, TickType_t queueWait) {
    lastAnimationType = animationMessage.animationType;
    message_data message;
    message.messageType = MSG_ANIMATION;
    memcpy(&message.payload.animation, &animationMessage, sizeof(animationMessage));
    if (addressId == -1) {
        memcpy(&message.targetAddress, broadcastAddress, sizeof(broadcastAddress));
    }
    else {
        memcpy(&message.targetAddress, addressList[addressId].address, sizeof(addressList[addressId].address));
    }
    // Master blinks immediately; clients use the original startTime
    message_animation masterAnimation = animationMessage;
    masterAnimation.animationParams.blink.startTime = esp_timer_get_time() + 10000;
    ledInstance->setAnimation(masterAnimation);
    // Latency-sensitive animations bypass the send queue and go direct
    if (animationMessage.animationType == BACKGROUND_SHIMMER ||
        animationMessage.animationType == MIDI) {
        WiFi.macAddress(message.senderAddress);
        esp_err_t r = esp_now_send(broadcastAddress, (uint8_t*)&message, ESPNOW_CLIENT_COMPAT_SIZE);
        if (r != ESP_OK) {
            ESP_LOGW("MSG", "esp_now_send failed: %d (TX queue full under shimmer load?)", r);
        }
    } else {
        pushToSendQueue(message, queueWait);
    }
}
// Distance mode 2: the louder the singing, the farther out the shimmer reaches.
// The clients already fade the shimmer out to a radius, so each frame's loudness
// becomes that radius, with nothing left beyond it, sent straight out just ahead
// of the frame. The quietest singing reaches a fifth of the way.
void MessageHandler::sendReach(int value) {
    message_midi_params p = getMidiParams();
    if (!p.distanceSwitch || p.distanceMode != 2) return;
    const float maxReach = p.distance > 0 ? (float)p.distance : getMaxDistanceFromCenter();
    if (maxReach <= 0.0f) return;
    float loudness = p.valMax > p.valMin ? (float)(value - p.valMin) / (float)(p.valMax - p.valMin) : 1.0f;
    loudness = constrain(loudness, 0.0f, 1.0f);
    const int reach = max(1, (int)lroundf(maxReach * (0.2f + 0.8f * loudness)));
    // the shimmer runs at up to 30 frames a second, the reach needn't keep up;
    // resent once a second unchanged, for a board that missed it
    static int lastReach = 0;
    static unsigned long lastSent = 0;
    const unsigned long since = millis() - lastSent;
    if (!(reach != lastReach && since >= 100) && since < 1000) return;
    lastReach = reach;
    lastSent = millis();
    p.distance = reach;
    p.distanceEdge = 0;
    message_data m = createMidiParamsMessage(p);
    esp_err_t r = esp_now_send(broadcastAddress, (uint8_t*)&m, ESPNOW_CLIENT_COMPAT_SIZE);
    if (r != ESP_OK) {
        ESP_LOGW("MSG", "esp_now_send failed: %d (reach)", r);
    }
}

void MessageHandler::startOTAUpdateTask() {
    xTaskCreatePinnedToCore(runOTAUpdateTaskWrapper, "runOTAUpdate", 10000, this, 2, &otaUpdateHandle, 0);
}
void MessageHandler::runOTAUpdateTaskWrapper(void *pvParameters) {
    MessageHandler *messageHandlerInstance = (MessageHandler *)pvParameters;
    messageHandlerInstance->runOTAUpdateTask();
}
// Called when a sync finishes. A board that announced while we were busy gets
// its turn now instead of having to shout again.
void MessageHandler::servicePendingAnnounce() {
    if (!pendingAnnounce) return;
    uint8_t mac[6];
    memcpy(mac, pendingAnnounceMac, 6);
    pendingAnnounce = false;
    if (memcmp(mac, emptyAddress, 6) == 0) return;
    int index = addOrGetAddressId(mac);
    if (index < 0) {
        LOG_I("MSG", "pending announce from %02x:%02x:%02x:%02x:%02x:%02x has no slot",
              mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return;
    }
    LOG_I("MSG", "servicing queued announce from board %d", index);
    stopAnimationLoop();
    setCurrentTimerIndex(index);
    setAvailable(index);
    startTimerSyncTask();
}

void MessageHandler::runOTAUpdateTask() {
    ESP_LOGI("OTA", "OTA update task started");
    int sent = 0;
    for (int i = 0; i < NUM_DEVICES; i++) {
        client_address item = getItemFromAddressList(i);
        if (item.active != ACTIVE) continue;
        if (!sendOtaRequest(i)) continue;

        ESP_LOGI("OTA", "Sent OTA request to device %d (%d/%d) — network %s, url %s",
                 item.id, ++sent, getNumDevices(),
                 strlen(_otaSsid) > 0 ? _otaSsid : "(client default)",
                 strlen(_otaUrl) > 0 ? _otaUrl : "(client default)");
        vTaskDelay(2000 / portTICK_PERIOD_MS);
    }
    ESP_LOGI("OTA", "OTA commands sent to %d devices", sent);
    vTaskDelete(otaUpdateHandle);
}

// One board, now. The pi decides who goes next for a rollout, since it is the
// one serving the firmware and can see who is still downloading.
bool MessageHandler::sendOtaRequest(int boardId) {
    if (boardId < 0 || boardId >= NUM_DEVICES) return false;
    client_address item = getItemFromAddressList(boardId);
    if (memcmp(item.address, emptyAddress, 6) == 0) return false;

    // the network and the url travel with the request: a board has no way
    // to know either one, and the firmware lives on the pi, whose address
    // depends on which of its two networks is currently up
    message_data msg;
    msg.messageType = MSG_OTA_REQUEST;
    memcpy(msg.targetAddress, item.address, 6);
    message_ota_request& req = msg.payload.otaRequest;
    strncpy(req.ssid,     _otaSsid,     sizeof(req.ssid) - 1);
    strncpy(req.password, _otaPassword, sizeof(req.password) - 1);
    strncpy(req.url,      _otaUrl,      sizeof(req.url) - 1);
    req.ssid[sizeof(req.ssid) - 1] = '\0';
    req.password[sizeof(req.password) - 1] = '\0';
    req.url[sizeof(req.url) - 1] = '\0';
    pushToSendQueue(msg);
    return true;
}

void MessageHandler::startCalculatePositionsTask() {
    if (calculatePositionsHandle != NULL && eTaskGetState(calculatePositionsHandle) != eDeleted) {
        ESP_LOGW("MSG", "Position solve already running, ignoring");
        return;
    }
    xTaskCreatePinnedToCore(calculatePositionsTaskWrapper, "calculatePositions", 10000, this, 2, &calculatePositionsHandle, 0);
}
void MessageHandler::calculatePositionsTaskWrapper(void *pvParameters) {
    MessageHandler *messageHandlerInstance = (MessageHandler *)pvParameters;
    messageHandlerInstance->runCalculatePositionsTask();
}
void MessageHandler::runCalculatePositionsTask() {
    while (true) {
        int solved = 0;
        int locations = 0;
        float worstResidual = 0.0f;
        for (int j = 0; j < NUM_CLAPS; j++) {
            if (clapTable[j].clapTime != 0) locations++;
        }
        for (int i = 0; i < NUM_DEVICES; i++) {
            if (memcmp(addressList[i].address, emptyAddress, 6) == 0) {
                continue;
            }

            // Prepare matrices for least squares
            int validClaps = 0;
            float A[NUM_CLAPS][2] = {0}; // Coefficients matrix
            float b[NUM_CLAPS] = {0};    // Constants vector

            // Reference point (first clap)
            float x1 = 0, y1 = 0, d1 = 0;
            bool referenceSet = false;

            for (int j = 0; j < NUM_CLAPS; j++) {
                if (clapTable[j].clapTime == 0) {
                    continue; // Skip if clap time is not set
                }

                float xj = clapTable[j].xPos;
                float yj = clapTable[j].yPos;
                float dj = addressList[i].distances[j];
                if (dj <= 0) {
                    continue; // client missed this clap, a zero distance would corrupt the solve
                }

                if (!referenceSet) {
                    // Set the first clap as the reference point
                    x1 = xj;
                    y1 = yj;
                    d1 = dj;
                    referenceSet = true;
                    continue;
                }

                // Fill the A matrix and b vector
                A[validClaps][0] = 2 * (xj - x1);
                A[validClaps][1] = 2 * (yj - y1);
                b[validClaps] = d1 * d1 - dj * dj - x1 * x1 - y1 * y1 + xj * xj + yj * yj;

                validClaps++;
            }

            // Ensure we have at least 3 valid claps for trilateration
            if (validClaps < 2) {
                ESP_LOGW("MSG", "Not enough claps for trilateration for device %d", i);
                continue;
            }

            // Solve the system using least squares
            float AtA[2][2] = {0}; // A^T * A
            float Atb[2] = {0};    // A^T * b

            for (int row = 0; row < validClaps; row++) {
                AtA[0][0] += A[row][0] * A[row][0];
                AtA[0][1] += A[row][0] * A[row][1];
                AtA[1][0] += A[row][1] * A[row][0];
                AtA[1][1] += A[row][1] * A[row][1];

                Atb[0] += A[row][0] * b[row];
                Atb[1] += A[row][1] * b[row];
            }

            // det near zero relative to the matrix scale means the claps are
            // (nearly) collinear and the solution would explode
            float det = AtA[0][0] * AtA[1][1] - AtA[0][1] * AtA[1][0];
            float trace = AtA[0][0] + AtA[1][1];
            if (fabsf(det) < 1e-3f * trace * trace) {
                ESP_LOGE("MSG", "Trilateration failed: claps are (nearly) collinear");
                continue;
            }

            // Invert AtA
            float invAtA[2][2] = {
                {AtA[1][1] / det, -AtA[0][1] / det},
                {-AtA[1][0] / det, AtA[0][0] / det}
            };

            // Calculate the position (x, y)
            float x = invAtA[0][0] * Atb[0] + invAtA[0][1] * Atb[1];
            float y = invAtA[1][0] * Atb[0] + invAtA[1][1] * Atb[1];

            // Store the calculated position
            addressList[i].xPos = x;
            addressList[i].yPos = y;
            solved++;

            // How far the measured distances sit from the solved point. Large on
            // every board means a constant offset (speaker latency), large on one
            // board means that board's measurements are bad.
            float sumSq = 0;
            int used = 0;
            for (int j = 0; j < NUM_CLAPS; j++) {
                if (clapTable[j].clapTime == 0) continue;
                float dj = addressList[i].distances[j];
                if (dj <= 0) continue;
                float dx = x - clapTable[j].xPos;
                float dy = y - clapTable[j].yPos;
                float err = sqrtf(dx * dx + dy * dy) - dj;
                sumSq += err * err;
                used++;
            }
            float residual = (used > 0) ? sqrtf(sumSq / used) : 0.0f;
            if (residual > worstResidual) worstResidual = residual;

            // the board needs its own position for the distance and position effects
            message_data configMessage = createConfigMessage(i);
            memcpy(configMessage.targetAddress, addressList[i].address, 6);
            pushToSendQueue(configMessage);

            ESP_LOGI("MSG", "Device %d position calculated: X=%.2f, Y=%.2f, residual %.2f m over %d locations",
                     i, x, y, residual, used);
            {
                JsonDocument doc;
                doc["event"]     = "position_result";
                doc["boardId"]   = i;
                doc["x"]         = x;
                doc["y"]         = y;
                doc["locations"] = used;
                doc["residual"]  = residual;
                serialSend(doc);
            }
        }

        for (int i = 0; i < NUM_DEVICES; i++) {
            if (memcmp(addressList[i].address, emptyAddress, 6) == 0) break;
            serialEmitBoard(i, addressList[i]);
        }
        {
            JsonDocument doc;
            doc["event"]  = "calibration_status";
            doc["status"] = 5;
            serialSend(doc);
        }
        {
            JsonDocument doc;
            doc["event"]         = "position_status";
            doc["status"]        = solved > 0 ? "solved" : "failed";
            doc["boards"]        = solved;
            doc["locations"]     = locations;
            doc["worstResidual"] = worstResidual;
            if (solved == 0) doc["reason"] = "no board heard three usable locations";
            serialSend(doc);
        }
        ESP_LOGI("MSG", "Trilateration done: %d boards from %d locations, worst residual %.2f m",
                 solved, locations, worstResidual);
        writeStructsToFile(addressList, NUM_DEVICES, "/clientAddress"); // keep the positions over a reboot
        vTaskDelete(calculatePositionsHandle);
    }
}

void MessageHandler::endCalibration() {
    message_data endMessage = createCommandMessage(CMD_END_CALIBRATION, true);
    pushToSendQueue(endMessage);

    startCalculatePositionsTask();
}

void MessageHandler::abortDistanceCalibration() {
    LOG_I("MSG", "Aborting distance calibration, resetting all data");
    burstActive = false;
    burstBatches = 0;
    burstTestBoard = -1;
    burstSubset = false;
    // Abort left distCalHandle set, so a burst task that was killed or wedged
    // blocked every later burst for good — and the refusal was silent, so there
    // was no way to tell and no way back short of rebooting the master. Abort is
    // the recovery path, so it has to actually clear it.
    if (distCalHandle != NULL) {
        TaskHandle_t h = distCalHandle;
        distCalHandle = NULL;
        if (eTaskGetState(h) != eDeleted) vTaskDelete(h);
        LOG_I("MSG", "cleared a stuck chirp burst task");
    }
    memset(chirpEmissions, 0, sizeof(chirpEmissions));
    clearClapMeasurements();
    message_data cancelMsg = createCommandMessage(CMD_CANCEL_CALIBRATION, true);
    pushToSendQueue(cancelMsg);
}

void MessageHandler::endDistanceCalibration() {
    ESP_LOGI("MSG", "Ending distance calibration");
    message_data endMessage = createCommandMessage(CMD_END_CALIBRATION, true);
    pushToSendQueue(endMessage);
    calculateDistances();

}

void MessageHandler::emitBurstStatus(const char* status, int chirpsHeard, int boardsMeasured, const char* reason) {
    JsonDocument doc;
    doc["event"]  = burstTestBoard >= 0 ? "latency_status"
                  : burstIsDistance     ? "distance_status" : "position_status";
    doc["status"] = status;
    doc["chirp"]  = chirpsHeard;
    doc["total"]  = CHIRP_BURST_COUNT;
    doc["slot"]   = burstSlot;
    doc["x"]      = burstX;
    doc["y"]      = burstY;
    doc["boards"] = boardsMeasured;
    if (burstBatches > 0) {
        doc["batch"]      = burstBatch;
        doc["batches"]    = burstBatches;
        doc["registered"] = burstBoards;
    }
    if (burstSubset) doc["subset"] = true;   // the pi keeps everyone else's results
    if (reason != nullptr) doc["reason"] = reason;
    serialSend(doc);
}

void MessageHandler::clearClapMeasurements() {
    if (xSemaphoreTake(configMutex, portMAX_DELAY) == pdTRUE) {
        clapIndex = 0;
        memset(clapTable, 0, sizeof(clap_table) * NUM_CLAPS);
        for (int i = 0; i < NUM_DEVICES; i++) {
            memset(addressList[i].distances, 0, sizeof(float) * NUM_CLAPS);
        }
        xSemaphoreGive(configMutex);
    }
}

// One spot, measured in batches: the slot is cleared once here, each batch fills
// in its own boards, and finishBurst records the spot once they are all in.
// Everything already recorded from other spots stays, and a subset run writes
// over its own boards only.
void MessageHandler::beginBurst(int slot, float xPos, float yPos, bool isDistance) {
    if (xSemaphoreTake(configMutex, portMAX_DELAY) == pdTRUE) {
        if (burstTestBoard < 0 && !burstSubset) {   // a latency test touches no recorded data
            memset(&clapTable[slot], 0, sizeof(clap_table));
            for (int i = 0; i < NUM_DEVICES; i++) {
                addressList[i].distances[slot] = 0.0f;
            }
        }
        burstSlot = slot;
        burstX = xPos;
        burstY = yPos;
        burstIsDistance = isDistance;
        xSemaphoreGive(configMutex);
    }
    burstChirpsHeard = 0;
    burstBoardsMeasured = 0;
    burstFirstEmission = 0;
    ESP_LOGI("MSG", "Chirp burst at slot %d, position (%.2f, %.2f)", slot, xPos, yPos);
}

void MessageHandler::runBurstBatches(int commandType) {
    int total = 0;
    while (total < NUM_DEVICES && memcmp(addressList[total].address, emptyAddress, 6) != 0) total++;
    if (total == 0) {
        emitBurstStatus("failed", 0, 0, "no boards registered");
        return;
    }
    if (burstTestBoard >= 0) {
        // a latency test syncs and hears one board only
        if (burstTestBoard >= total) {
            emitBurstStatus("failed", 0, 0, "no such board");
            return;
        }
        burstIds[0] = burstTestBoard;
        burstIdCount = 1;
    } else if (burstSubset) {
        // the boards asked for, each once, and only those that exist
        bool seen[NUM_DEVICES] = {};
        int count = 0;
        for (int k = 0; k < burstIdCount; k++) {
            int id = burstIds[k];
            if (id < 0 || id >= total || seen[id]) continue;
            seen[id] = true;
            burstIds[count++] = id;
        }
        burstIdCount = count;
        if (count == 0) {
            emitBurstStatus("failed", 0, 0, "no such board");
            return;
        }
    } else {
        for (int i = 0; i < total; i++) burstIds[i] = i;
        burstIdCount = total;
    }
    burstBoards = burstIdCount;
    burstBatches = (burstIdCount + CALIBRATION_BATCH_SIZE - 1) / CALIBRATION_BATCH_SIZE;
    // even batches rather than 20s and a straggler, the largest one sets the drift
    const int perBatch = (burstIdCount + burstBatches - 1) / burstBatches;
    LOG_I("MSG", "measuring %d board(s) in %d batch(es) of up to %d", burstIdCount, burstBatches, perBatch);
    for (int b = 0; b < burstBatches; b++) {
        const int first = b * perBatch;
        const int end = (first + perBatch < burstIdCount) ? first + perBatch : burstIdCount;
        if (first >= end) break;
        burstBatch = b + 1;
        if (!runBurstBatch(commandType, burstIds + first, end - first)) return;
    }
    finishBurst();
}

// The command stays a broadcast, so every board's windows line up with the
// emitter's — unicasting it to the batch would stagger them by the send time.
// So every board hears every batch's chirps, and only this batch's reports count.
bool MessageHandler::runBurstBatch(int commandType, const int* ids, int boardCount) {
    emitBurstStatus("running", 0, burstBoardsMeasured);   // syncing this batch
    // A board that did not confirm keeps whatever offset it last had, minutes or
    // hours old, and a stale clock is a consistent wrong distance that no outlier
    // rule can see. It sits this batch out and keeps the distance it had.
    int stale = 0;
    for (int k = 0; k < boardCount; k++) {
        bool synced = runTimerSyncAt(ids[k]);
        burstListening[ids[k]] = synced;
        if (!synced) stale++;
    }
    if (stale > 0) {
        LOG_I("MSG", "batch %d: %d of %d board(s) did not confirm the resync, not measured", burstBatch, stale, boardCount);
    }
    // Starting the chirps stops whatever every board is showing, so leave the
    // last board's green blink (1.5 s) time to finish — the emitter's sync below
    // adds at least another 0.6 s.
    vTaskDelay(pdMS_TO_TICKS(1000));
    // The emitter last, right before its chirps: a stale emitter clock shifts
    // every board in the batch alike, and differently from the next batch.
    // Without a fresh confirmation its stamps could be a whole master generation
    // out, which reads as tens of metres of flight and is silently discarded
    // downstream. Say so instead of measuring it.
    if (!runClapDeviceTimerSync()) {
        for (int k = 0; k < boardCount; k++) burstListening[ids[k]] = false;
        emitBurstStatus("failed", burstChirpsHeard, burstBoardsMeasured,
            "emitter clock not confirmed — its chirp timestamps would be meaningless");
        return false;
    }
    memset(chirpEmissions, 0, sizeof(chirpEmissions));
    memset(burstSamples, 0, sizeof(burstSamples));
    burstActive = true;
    message_data commandMessage = createCommandMessage(commandType, true);
    pushToSendQueue(commandMessage);
    // the burst runs unattended on the emitter and the clients, wait it out
    // plus a settle window for the last replies to land
    vTaskDelay(pdMS_TO_TICKS(CHIRP_BURST_COUNT * CHIRP_BURST_PERIOD_MS + DIST_CAL_SETTLE_MS));
    for (int k = 0; k < boardCount; k++) burstListening[ids[k]] = false;   // a reply this late belongs to no batch
    if (!burstActive) {
        // aborted while the chirps were still running, nothing left to average
        ESP_LOGI("MSG", "Chirp burst was aborted, skipping the average");
        return false;
    }
    burstActive = false;

    int heard = 0;
    for (int c = 0; c < CHIRP_BURST_COUNT; c++) {
        if (chirpEmissions[c] == 0) continue;
        if (burstFirstEmission == 0) burstFirstEmission = chirpEmissions[c];
        heard++;
    }
    burstChirpsHeard += heard;
    if (heard == 0) {
        // no stamps to measure against: this batch misses the spot, the next may not
        LOG_I("MSG", "batch %d: chirp device never reported, its %d boards miss this spot",
              burstBatch, boardCount);
        return true;
    }

    // Ten chirps in, one distance per board out: outliers dropped, the rest averaged.
    for (int k = 0; k < boardCount; k++) {
        const int i = ids[k];
        float samples[CHIRP_BURST_COUNT];
        int count = 0;
        for (int c = 0; c < CHIRP_BURST_COUNT; c++) {
            if (burstSamples[i][c] > 0) samples[count++] = burstSamples[i][c];
        }
        int kept = 0;
        float distance = averageWithoutOutliers(samples, count, kept);
        if (count > 0) burstBoardsMeasured++;
        if (burstTestBoard >= 0) {
            // all ten readings in one line, missing ones as 0: per-chirp lines
            // can be damaged on the way to the pi, and the test needs every one
            JsonDocument doc;
            doc["event"]    = "latency_burst";
            doc["boardId"]  = i;
            doc["distance"] = (count > 0) ? distance : 0.0f;
            doc["kept"]     = kept;
            doc["chirps"]   = count;
            JsonArray readings = doc["d"].to<JsonArray>();
            for (int c = 0; c < CHIRP_BURST_COUNT; c++) readings.add(burstSamples[i][c]);
            serialSend(doc);
            continue;
        }
        addressList[i].distances[burstSlot] = (count > 0) ? distance : 0.0f;
        ESP_LOGI("MSG", "Device %d at slot %d: %.2f m (%d of %d chirps kept)",
                 i, burstSlot, addressList[i].distances[burstSlot], kept, count);
        JsonDocument doc;
        doc["event"]    = "chirp_distance";
        doc["boardId"]  = i;
        doc["slot"]     = burstSlot;
        doc["distance"] = addressList[i].distances[burstSlot];
        doc["kept"]     = kept;
        doc["chirps"]   = count;
        serialSend(doc);
        // A distance calibration is the one spot, so this already is the board's
        // distance from the centre. Reported with its batch: all of them at once
        // at the end was 30 KB in a fraction of a second, and the pi lost a third.
        if (burstIsDistance && count > 0) {
            addressList[i].distanceFromCenter = distance;
            serialEmitBoard(i, addressList[i]);
        }
    }
    return true;
}

// All batches in, the spot is recorded once.
void MessageHandler::finishBurst() {
    message_data endMessage = createCommandMessage(CMD_END_CALIBRATION, true);
    pushToSendQueue(endMessage);

    if (burstChirpsHeard == 0) {
        // no emitter, no measurements
        ESP_LOGE("MSG", "Chirp device never reported, nothing to record");
        emitBurstStatus("failed", 0, 0, "no chirps from the chirp device");
        return;
    }
    if (burstBoardsMeasured == 0) {
        // the spot stays unrecorded so the operator can just chirp again from it
        ESP_LOGW("MSG", "Nobody heard the burst at slot %d, not recording the spot", burstSlot);
        emitBurstStatus("failed", burstChirpsHeard, 0, "no board heard the chirps");
        return;
    }

    // a slot only counts for the solver once it carries the emitter's spot and
    // the moment it fired there — and a latency test records no spot at all
    if (burstTestBoard < 0) {
        if (xSemaphoreTake(configMutex, portMAX_DELAY) == pdTRUE) {
            clapTable[burstSlot].xPos = burstX;
            clapTable[burstSlot].yPos = burstY;
            clapTable[burstSlot].clapTime = burstFirstEmission;
            if (!burstIsDistance && burstSlot == clapIndex && clapIndex < NUM_CLAPS) clapIndex++;
            xSemaphoreGive(configMutex);
        }
        if (burstIsDistance) sendDistances();
    }
    ESP_LOGI("MSG", "Burst at slot %d done, %d chirps, %d boards measured",
             burstSlot, burstChirpsHeard, burstBoardsMeasured);
    emitBurstStatus("done", burstChirpsHeard, burstBoardsMeasured);
}

void MessageHandler::recordChirpEmission(int chirpIndex, unsigned long long emissionTime) {
    if (chirpIndex < 0 || chirpIndex >= CHIRP_BURST_COUNT) return;
    chirpEmissions[chirpIndex] = emissionTime;
}

// A distance run's boards already know their distance on the master and the pi,
// each from its batch. Now the boards themselves: every one measured gets its
// own, everyone the farthest, which scales their distance effects; then it is
// kept over a reboot. One that heard nothing keeps what it had.
void MessageHandler::sendDistances() {
    for (int k = 0; k < burstIdCount; k++) {
        const int i = burstIds[k];
        if (addressList[i].distances[burstSlot] <= 0) continue;
        message_data configMessage = createConfigMessage(i);
        memcpy(configMessage.targetAddress, addressList[i].address, 6);
        pushToSendQueue(configMessage);
    }
    message_data maxDistMsg = createCommandMessage(CMD_SET_MAX_DISTANCE, true);
    maxDistMsg.payload.command.param = getMaxDistanceFromCenter();
    pushToSendQueue(maxDistMsg);
    writeStructsToFile(addressList, NUM_DEVICES, "/clientAddress");
}

// A distance typed in by hand, for a board the chirps got wrong or never reached.
// The board learns its own, every board the farthest, and the pi sees it at once.
void MessageHandler::setBoardDistance(int boardId, float distance) {
    if (boardId < 0 || boardId >= NUM_DEVICES) return;
    if (memcmp(addressList[boardId].address, emptyAddress, 6) == 0) return;
    addressList[boardId].distanceFromCenter = distance > 0.0f ? distance : 0.0f;
    message_data configMessage = createConfigMessage(boardId);
    pushToSendQueue(configMessage);
    message_data maxDistMsg = createCommandMessage(CMD_SET_MAX_DISTANCE, true);
    maxDistMsg.payload.command.param = getMaxDistanceFromCenter();
    pushToSendQueue(maxDistMsg);
    writeStructsToFile(addressList, NUM_DEVICES, "/clientAddress");
    serialEmitBoard(boardId, addressList[boardId]);
}

void MessageHandler::calculateDistances() {
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) {
            continue;
        }
        float measurements[NUM_CLAPS];
        int measured = 0;
        for (int j = 0; j < NUM_CLAPS; j++) {
            if (clapTable[j].clapTime == 0) {
                continue;
            }
            if (addressList[i].distances[j] <= 0) {
                continue;
            }
            measurements[measured++] = addressList[i].distances[j];
        }
        int kept = 0;
        if (measured > 0) {
            addressList[i].distanceFromCenter = averageWithoutOutliers(measurements, measured, kept);
            ESP_LOGI("MSG", "Device %d distance from center: %.2f m (%d of %d chirps kept)",
                     i, addressList[i].distanceFromCenter, kept, measured);
        } else {
            // heard nothing is not the same as standing at the emitter, keep what we had
            ESP_LOGW("MSG", "Device %d heard no chirp, keeping %.2f m",
                     i, addressList[i].distanceFromCenter);
        }
        if (measured == 0) continue;
        serialEmitBoard(i, addressList[i]);
        message_data configMessage = createConfigMessage(i);
        memcpy(configMessage.targetAddress, addressList[i].address, 6);
        pushToSendQueue(configMessage);
    }

    float maxDist = getMaxDistanceFromCenter();
    ESP_LOGI("MSG", "Broadcasting max distance: %.2f m", maxDist);
    message_data maxDistMsg = createCommandMessage(CMD_SET_MAX_DISTANCE, true);
    maxDistMsg.payload.command.param = maxDist;
    pushToSendQueue(maxDistMsg);

    writeStructsToFile(addressList, NUM_DEVICES, "/clientAddress"); // keep the distances over a reboot
}

void MessageHandler::startCalibrationMaster() {
    if (xSemaphoreTake(configMutex, portMAX_DELAY) == pdTRUE) {
        ESP_LOGI("MSG", "Starting calibration as master");
        clapIndex = 0;
        memset(clapTable, 0, sizeof(clap_table) * NUM_CLAPS);
        message_data startMessage = createCommandMessage(CMD_START_CALIBRATION, true);
        pushToSendQueue(startMessage);
        xSemaphoreGive(configMutex);
    }
}

// Distance from the centre is a single spot, so it always measures slot 0 and
// drops whatever else was in the table
void MessageHandler::startDistanceCalibrationMaster() {
    ESP_LOGI("MSG", "Starting Distance calibration as master");
    clearClapMeasurements();
    startChirpBurstTask(CMD_START_DISTANCE_CALIBRATION, 0, 0.0f, 0.0f, true);
}

// The chirp device stands at a known spot: one burst gives every board its
// distance to that spot. Three or more spots and the solver can trilaterate.
void MessageHandler::chirpAtPosition(float xPos, float yPos) {
    int slot = getClapIndex();
    if (slot < 0 || slot >= NUM_CLAPS) {
        ESP_LOGW("MSG", "No measurement slots left (%d), reset the calibration first", slot);
        burstIsDistance = false;
        emitBurstStatus("failed", 0, 0, "no measurement slots left, reset first");
        return;
    }
    startChirpBurstTask(slot == 0 ? CMD_START_DISTANCE_CALIBRATION : CMD_CONTINUE_DISTANCE_CALIBRATION,
                        slot, xPos, yPos, false);
}

// For timing the audio path: one board at a known distance listens to a full
// burst, its ten readings come back in one line, and nothing is recorded — no
// slot, no distance, no flash write — so it can run a hundred times in a row.
void MessageHandler::startLatencyBurst(int boardId) {
    startChirpBurstTask(CMD_CONTINUE_DISTANCE_CALIBRATION, 0, 0.0f, 0.0f, false, boardId);
}

// Clock offsets drift tens of µs per second, refresh every participant
// right before the measurement, then send the calibration command
struct ChirpBurstArgs { MessageHandler* self; int commandType; int slot; float xPos; float yPos; bool isDistance; int testBoard; };

// One command runs the whole spot: for each batch of boards a resync, the
// emitter's sync and one burst of CHIRP_BURST_COUNT chirps counted off by the
// emitter and the clients themselves, then the averages.
void MessageHandler::startChirpBurstTask(int commandType, int slot, float xPos, float yPos, bool isDistance, int testBoard,
                                         const int* boards, int boardCount) {
    // a refusal goes to whoever asked, without relabelling the spot that is
    // still running — a batched one runs long enough to be clicked over
    auto refuse = [&](const char* reason) {
        bool runningIsDistance = burstIsDistance;
        int runningTestBoard = burstTestBoard;
        burstIsDistance = isDistance;
        burstTestBoard = testBoard;
        emitBurstStatus("failed", 0, 0, reason);
        burstIsDistance = runningIsDistance;
        burstTestBoard = runningTestBoard;
    };
    if (distCalHandle != NULL) {
        // Silent before: ESP_LOGW is compiled out at CORE_DEBUG_LEVEL=0 and no
        // event was emitted, so a stuck handle refused every future burst with
        // no trace anywhere — the UI just kept reporting that no board heard
        // the chirps, which was true and entirely uninformative.
        LOG_I("MSG", "Chirp burst refused: a previous one never finished");
        refuse("a chirp burst is already running, or a previous one never finished — abort it and retry");
        return;
    }
    if (fastResyncHandle != NULL) {
        // both resync through runTimerSyncAt, which syncs one board at a time
        refuse("a resync is still running — chirp again once it is done");
        return;
    }
    if (allTimerSyncHandle != NULL || (timerSyncHandle != NULL && eTaskGetState(timerSyncHandle) != eDeleted)) {
        // while a sync runs the radio callback drops every frame but that
        // board's confirmation: the batch's resyncs, the emitter's stamps, the replies
        refuse("a sync is still running — chirp again once it is done");
        return;
    }
    stopWave();   // no flashes while the boards listen
    // nothing is running to read these, so they are set here: no list is every board
    burstSubset = boardCount > 0;
    burstIdCount = 0;
    for (int k = 0; k < boardCount && k < NUM_DEVICES; k++) burstIds[burstIdCount++] = boards[k];
    auto* args = new ChirpBurstArgs{this, commandType, slot, xPos, yPos, isDistance, testBoard};
    xTaskCreatePinnedToCore([](void* pv) {
        auto* a = (ChirpBurstArgs*)pv;
        MessageHandler* self = a->self;
        ChirpBurstArgs burst = *a;
        delete a;
        bool animationWasRunning = self->animationLoopHandle != NULL;
        if (animationWasRunning) {
            self->stopAnimationLoop();
        }
        // sets the burst kind before anything reports, or a refusal names itself
        // under the wrong event and the UI listening for it never hears
        self->burstTestBoard = burst.testBoard;
        self->beginBurst(burst.slot, burst.xPos, burst.yPos, burst.isDistance);
        self->runBurstBatches(burst.commandType);
        self->burstBatches = 0;
        self->burstTestBoard = -1;
        self->burstSubset = false;
        if (animationWasRunning) {
            self->resumeAnimationLoop();
        }
        self->distCalHandle = NULL;
        self->servicePendingAnnounce();   // a board that announced while the burst ran
        vTaskDelete(NULL);
    }, "chirpBurst", 8192, args, 2, &distCalHandle, 1);
}

void MessageHandler::cancelCalibration() {
    ESP_LOGI("MSG", "Cancelling calibration");
    message_data cancelCalibrationMessage = createCommandMessage(CMD_CANCEL_CALIBRATION, true);
    pushToSendQueue(cancelCalibrationMessage);
    setLastClapTime(0);
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) {
            continue;
        }
        addressList[i].distances[clapIndex] = 0;
    }
}
void MessageHandler::continueCalibration(float xPos, float yPos) {
    setClap(xPos, yPos);
    clapIndex++;
    message_data continueMessage = createCommandMessage(CMD_CONTINUE_CALIBRATION, true);
    pushToSendQueue(continueMessage);
}

// Same thing again, a full burst that replaces the previous measurements
void MessageHandler::continueDistanceCalibration() {
    clearClapMeasurements();
    startChirpBurstTask(CMD_CONTINUE_DISTANCE_CALIBRATION, 0, 0.0f, 0.0f, true);
}

// The boards given, measured again from where the chirp device stood for the
// distance calibration; every other board keeps its distance, so a few that
// missed don't cost a whole run.
void MessageHandler::recalibrateDistances(const int* boards, int count) {
    if (count <= 0) return;   // no list would mean every board
    startChirpBurstTask(CMD_CONTINUE_DISTANCE_CALIBRATION, 0, 0.0f, 0.0f, true, -1, boards, count);
}

// A wave in flight: boards nearest the chirp spot first, each with its own
// start time, and the animation they are all sent.
static message_animation waveAnim;
static int waveIds[NUM_DEVICES];
static unsigned long long waveDue[NUM_DEVICES];
static int waveCount = 0;
// 0: one pass. Otherwise a new wave every wavePeriodUs, each board switched off
// waveOffAfterUs after its start: the clients' breath only ever repeats itself,
// with no dark between one breath and the next
static unsigned long long wavePeriodUs = 0;
static unsigned long long waveOffAfterUs = 0;
static int waveRound[NUM_DEVICES];      // the wave each board is in
static bool waveLit[NUM_DEVICES];       // started in it, the OFF still to come
static TaskHandle_t waveHandle = NULL;
static volatile bool waveStop = false;
// a client takes a start more than 5 s ahead for a stale clock and starts at
// once, so each board hears of its start only this long before
static constexpr unsigned long long WAVE_SEND_AHEAD_US = 2000000ULL;

// Straight into the send queue: sendAnimation would also make each one the
// master's last animation, and the dashboard would read OFF between waves
static void sendToBoard(MessageHandler* handler, const message_animation& a, int boardId) {
    message_data m;
    m.messageType = MSG_ANIMATION;
    memcpy(&m.payload.animation, &a, sizeof(a));
    memcpy(m.targetAddress, handler->getItemFromAddressList(boardId).address, 6);
    handler->pushToSendQueue(m, pdMS_TO_TICKS(3000));   // a full queue mustn't drop a board
}

static void sendWaveStart(MessageHandler* handler, int k, unsigned long long due) {
    message_animation a = waveAnim;
    if (a.animationType == BREATH) a.animationParams.breath.startTime = due;
    else a.animationParams.blink.startTime = due;
    sendToBoard(handler, a, waveIds[k]);
}

static void waitUntil(unsigned long long at) {
    while (!waveStop && esp_timer_get_time() < at) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void runWave(void* p) {
    MessageHandler* handler = (MessageHandler*)p;
    if (wavePeriodUs == 0) {
        for (int k = 0; k < waveCount && !waveStop; k++) {
            waitUntil(waveDue[k] - WAVE_SEND_AHEAD_US);
            if (!waveStop) sendWaveStart(handler, k, waveDue[k]);
        }
    } else {
        for (int k = 0; k < waveCount; k++) {
            waveRound[k] = 0;
            waveLit[k] = false;
        }
        // whichever board's next message is due soonest: its start, or the OFF
        // that ends its breath. A board's next start only goes after its OFF.
        while (!waveStop) {
            int next = 0;
            unsigned long long nextAt = ~0ULL;
            for (int k = 0; k < waveCount; k++) {
                const unsigned long long due = waveDue[k] + waveRound[k] * wavePeriodUs;
                const unsigned long long at = waveLit[k] ? due + waveOffAfterUs : due - WAVE_SEND_AHEAD_US;
                if (at < nextAt) { nextAt = at; next = k; }
            }
            waitUntil(nextAt);
            if (waveStop) break;
            const unsigned long long due = waveDue[next] + waveRound[next] * wavePeriodUs;
            if (!waveLit[next]) {
                sendWaveStart(handler, next, due);
                waveLit[next] = true;
            } else {
                message_animation off{};
                off.animationType = OFF;
                sendToBoard(handler, off, waveIds[next]);
                waveLit[next] = false;
                waveRound[next]++;
            }
        }
    }
    waveStop = false;
    waveHandle = NULL;
    vTaskDelete(NULL);
}

// Sends `anim` board by board, each starting `usPerMetre` later for every metre
// it stands from the chirp spot. Boards without a distance start first when
// `unmeasuredToo`, otherwise they are left out. With a `periodUs`, again and
// again, each board switched off `offAfterUs` after every start. Gives how many
// boards it sends to.
int MessageHandler::startWave(const message_animation& anim, float usPerMetre, bool unmeasuredToo,
                              unsigned long long periodUs, unsigned long long offAfterUs) {
    stopWave();
    // every board acked one after the other takes a moment, the nearest have to make it
    const unsigned long long start = esp_timer_get_time() + 2000000ULL;
    waveAnim = anim;
    wavePeriodUs = periodUs;
    waveOffAfterUs = offAfterUs;
    lastAnimationType = anim.animationType;
    waveCount = 0;
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) continue;
        float d = addressList[i].distanceFromCenter;
        if (d <= 0.0f) {
            if (!unmeasuredToo) continue;
            d = 0.0f;
        }
        const unsigned long long due = start + (unsigned long long)(d * usPerMetre);
        int k = waveCount++;
        for (; k > 0 && waveDue[k - 1] > due; k--) {
            waveDue[k] = waveDue[k - 1];
            waveIds[k] = waveIds[k - 1];
        }
        waveDue[k] = due;
        waveIds[k] = i;
    }
    if (waveCount > 0) {
        xTaskCreatePinnedToCore(runWave, "wave", 4096, this, 2, &waveHandle, 0);
    }
    return waveCount;
}

// Every board with a distance flashes once, when a ring moving out from the
// chirp spot at `speed` m/s would pass it, so one with a wrong distance flashes
// out of turn. Built on the blink, which waits for its own start time on the
// synced clock, so the clients need nothing new. Their breath can't do a single
// pulse: its task returns at the end, and a returning task reboots the board.
int MessageHandler::sendDistanceWave(float speed, int duration, int brightness) {
    if (distCalHandle != NULL) return -1;   // the boards are listening for chirps
    setAnimationLoopEnabled(false);
    stopAllAnimations();
    message_animation a{};
    a.animationType = BLINK;
    a.animationParams.blink.brightness  = brightness;
    a.animationParams.blink.duration    = duration;
    a.animationParams.blink.repetitions = 1;
    return startWave(a, 1000000.0f / speed, false);
}

// The clients' own ripple runs inward: each adds its share of the spread to its
// phase, which puts the farthest ahead. Started board by board instead, the
// farthest last, it runs outward, the way the breath was meant to. With
// `waveEveryMs` each board breathes once per wave and stays dark until the next
// one leaves the middle, so separate rings run through the forest.
void MessageHandler::sendBreath(message_animation anim, int waveEveryMs) {
    // the idle loop's blinks broke into the ripple
    setAnimationLoopEnabled(false);
    stopAllAnimations();
    const float maxDist = getMaxDistanceFromCenter();
    const float usPerMetre = maxDist > 0.0f ? anim.animationParams.breath.spreadDelay * 1000.0f / maxDist : 0.0f;
    anim.animationParams.breath.spreadDelay = 0;
    // a breath that ends returns from its task, and that reboots the client
    anim.animationParams.breath.repetitions = 0;
    if (anim.animationParams.breath.cycleDuration == 0) anim.animationParams.breath.cycleDuration = 4000;
    unsigned long long periodUs = 0, offAfterUs = 0;
    if (waveEveryMs > 0) {
        // a hair past one breath: a cycle runs a little long, and cut a moment
        // early or late its tail or the next one's start is all but dark anyway
        offAfterUs = anim.animationParams.breath.cycleDuration * 1020ULL;
        // the next start has to reach the board after its OFF
        periodUs = max((unsigned long long)waveEveryMs * 1000ULL, offAfterUs + 600000ULL);
    }
    if (startWave(anim, usPerMetre, true, periodUs, offAfterUs) == 0) {
        anim.animationParams.breath.startTime = esp_timer_get_time() + 1000000ULL;
        sendAnimation(anim, -1);   // no list to go by: all in step
    }
}

bool MessageHandler::isWaveRunning() {
    return waveHandle != NULL;
}

// Distance views, to check the calibration by eye: every board a colour by its
// distance. Each gets one long blink, which goes dark by itself; a new view only
// sends to the boards whose colour changed, so the radius slider keeps up.
struct ViewColour {
    uint8_t hue, sat, bri;   // bri 0: dark
    bool operator==(const ViewColour& o) const { return hue == o.hue && sat == o.sat && bri == o.bri; }
};
static ViewColour viewWant[NUM_DEVICES], viewShown[NUM_DEVICES];
static int viewSeconds = 300;
static volatile bool viewActive = false;
static TaskHandle_t viewHandle = NULL;
// the alternating palette: red, green, blue, yellow, neighbours far apart
static const uint8_t VIEW_ALTERNATE[] = {0, 96, 160, 64};

static void runView(void* p) {
    MessageHandler* handler = (MessageHandler*)p;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // a view changed while this ran wakes it again, and only what still differs goes
        for (int i = 0; i < NUM_DEVICES; i++) {
            const ViewColour c = viewWant[i];
            if (c == viewShown[i]) continue;
            message_animation a{};
            if (c.bri == 0) {
                a.animationType = OFF;
            } else {
                a.animationType = BLINK;
                a.animationParams.blink.hue         = c.hue;
                a.animationParams.blink.saturation  = c.sat;
                a.animationParams.blink.brightness  = c.bri;
                a.animationParams.blink.duration    = viewSeconds * 1000;
                a.animationParams.blink.repetitions = 1;
                a.animationParams.blink.startTime   = esp_timer_get_time() + 100000ULL;
            }
            sendToBoard(handler, a, i);
            viewShown[i] = c;
        }
    }
}

// mode 0 off, 1 bands: [lo, hi) in `bands` bands, palette 0 rainbow (in order,
// red out to pink) or 1 alternating; boards without a distance dim white when
// `unmeasured`. 2 radius: the boards within `radius` white. `fresh` sends every
// board again, a slider step only the ones that changed.
void MessageHandler::showDistanceView(int mode, float lo, float hi, int bands, int palette, float radius,
                                      int brightness, int seconds, bool unmeasured, bool fresh) {
    if (mode == 0) {
        viewActive = false;
        stopAllAnimations();   // OFF to all, so nothing is left to send
        for (int i = 0; i < NUM_DEVICES; i++) viewWant[i] = viewShown[i] = ViewColour{0, 0, 0};
        return;
    }
    if (!viewActive) {
        setAnimationLoopEnabled(false);
        stopAllAnimations();
        for (int i = 0; i < NUM_DEVICES; i++) viewShown[i] = ViewColour{0, 0, 0};
        viewActive = true;
    }
    if (bands < 1) bands = 1;
    const uint8_t bri = (uint8_t)constrain(brightness, 1, 255);
    viewSeconds = constrain(seconds, 10, 3600);
    for (int i = 0; i < NUM_DEVICES; i++) {
        ViewColour c{0, 0, 0};
        const float d = addressList[i].distanceFromCenter;
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) {
            // no board
        } else if (d <= 0.0f) {
            if (mode == 1 && unmeasured) c = ViewColour{0, 0, (uint8_t)max(1, bri / 3)};
        } else if (mode == 1) {
            if (d >= lo && d < hi && hi > lo) {
                int k = (int)((d - lo) / ((hi - lo) / bands));
                if (k >= bands) k = bands - 1;
                const uint8_t hue = palette == 1 ? VIEW_ALTERNATE[k % 4]
                                                 : (uint8_t)(bands > 1 ? k * 224 / (bands - 1) : 0);
                c = ViewColour{hue, 255, bri};
            }
        } else if (d <= radius) {
            c = ViewColour{0, 0, bri};
        }
        viewWant[i] = c;
        if (fresh) viewShown[i] = ViewColour{1, 1, 1};   // nothing it could be: sent again
    }
    if (viewHandle == NULL) {
        xTaskCreatePinnedToCore(runView, "distanceView", 4096, this, 2, &viewHandle, 0);
    }
    xTaskNotifyGive(viewHandle);
}

bool MessageHandler::isViewActive() {
    return viewActive;
}

void MessageHandler::stopWave() {
    if (waveHandle == NULL) return;
    waveStop = true;
    for (int i = 0; i < 50 && waveHandle != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (waveHandle != NULL) {   // wedged in a send
        vTaskDelete(waveHandle);
        waveHandle = NULL;
    }
    waveStop = false;
}

// Singing, MIDI or the headband sent a frame in the last MUSIC_HOLD_MS. A held
// note at one volume is still resent every 300 ms.
bool MessageHandler::musicActive() {
    unsigned long long last = getLastMidiTime();
    return last > 0 && millis() - last < MUSIC_HOLD_MS;
}

// The first frame after a pause takes the lamps over: whatever played stops at
// once, rather than when its own messages run out, and handleSend keeps anything
// else off the air while the music lasts. Called before each frame goes out.
// Asks, never waits: this is the music path.
void MessageHandler::musicTakeover() {
    const bool already = musicActive();
    setLastMidiTime(millis());   // handleSend holds the rest back from here on
    if (already) return;
    requestAnimationLoopStop();
    if (waveHandle != NULL) waveStop = true;
    if (darkroomHandle != NULL) darkroomStop = true;
    if (lastAnimationType == OFF || lastAnimationType == MIDI || lastAnimationType == BACKGROUND_SHIMMER) return;
    // straight out, ahead of the frame: a lamp waiting on a queued OFF would
    // play its animation a moment longer
    message_animation off{};
    off.animationType = OFF;
    message_data m;
    m.messageType = MSG_ANIMATION;
    memcpy(&m.payload.animation, &off, sizeof(off));
    memcpy(m.targetAddress, broadcastAddress, 6);
    WiFi.macAddress(m.senderAddress);
    esp_now_send(broadcastAddress, (uint8_t*)&m, ESPNOW_CLIENT_COMPAT_SIZE);
    lastAnimationType = OFF;
}
void MessageHandler::commandCalibrate(int boardId) {
    message_data commandMessage = createCommandMessage(CMD_START_CALIBRATION, false);
    memcpy(commandMessage.targetAddress, addressList[boardId].address, sizeof(addressList[boardId].address));
    pushToSendQueue(commandMessage);
}

void MessageHandler::startAnimationLoopTask() {
    animationLoopEnabled = true; // explicit start, restores may bring it back
    if (animationLoopHandle != NULL) return;
    animationLoopStop = false;
    xTaskCreatePinnedToCore(runAnimationLoopWrapper, "runAnimationLoop", 10000, this, 2, &animationLoopHandle, 0);
}
void MessageHandler::runAnimationLoopWrapper(void *pvParameters) {
    MessageHandler *messageHandlerInstance = (MessageHandler *)pvParameters;
    messageHandlerInstance->runAnimationLoop();
}

// The idle loop plays the drift whenever nothing else has the lamps: not while
// music was heard and its five idle minutes haven't passed (lastMidiTime is
// cleared then), not over a hearth, breath, candle or bioluminescence, and only
// after a blink or strobe has finished. Once it is on it is resent every
// DRIFT_RESEND_MS, which the lamps take as new settings, not a restart, so a
// board that rebooted or missed it falls in within that.
void MessageHandler::runAnimationLoop() {
    const TickType_t SLICE = pdMS_TO_TICKS(50);
    const unsigned long DRIFT_RESEND_MS = 20000;
    unsigned long sentAt = 0;
    bool sent = false;
    while (!animationLoopStop) {
        vTaskDelay(SLICE);
        const animationEnum last = lastAnimationType;
        if (!driftNow) {
            if (getLastMidiTime() != 0) continue;
            if (last == HEARTH || last == BREATH || last == BIOLUMINESCENCE || last == CANDLE) continue;
            if (last == DRIFT && sent && !driftChanged && millis() - sentAt < DRIFT_RESEND_MS) continue;
            if (last != DRIFT && last != OFF && last != MIDI && last != BACKGROUND_SHIMMER) {
                const TickType_t wait = ledInstance->getNextAnimationTicks();
                for (TickType_t waited = 0; waited < wait && !animationLoopStop && !driftNow; waited += SLICE) {
                    vTaskDelay(SLICE);
                }
                if (animationLoopStop) break;
            }
        }
        driftNow = false;
        driftChanged = false;
        message_animation drift;
        drift.animationType = DRIFT;
        drift.animationParams.drift = getDriftParams();
        drift.animationParams.drift.lampCount = (uint16_t)max(1, getNumDevices());
        sendAnimation(drift, -1);
        sentAt = millis();
        sent = true;
    }
    // exit on our own terms so nobody vTaskDeletes us mid-send
    animationLoopHandle = NULL;
    vTaskDelete(NULL);
}

void MessageHandler::setDriftParams(const animation_drift& params) {
    if (xSemaphoreTake(configMutex, portMAX_DELAY) == pdTRUE) {
        driftParams = params;
        xSemaphoreGive(configMutex);
    }
    driftChanged = true;
}

animation_drift MessageHandler::getDriftParams() {
    animation_drift params;
    if (xSemaphoreTake(configMutex, portMAX_DELAY) == pdTRUE) {
        params = driftParams;
        xSemaphoreGive(configMutex);
    }
    return params;
}

// Asked for by hand: on now, over whatever plays, and the music's five idle
// minutes let go of
void MessageHandler::startDrift() {
    setLastMidiTime(0);
    driftNow = true;
    startAnimationLoopTask();
}

// Stop the idle animation loop safely. Never vTaskDelete it: it runs pinned to
// core 0 while callers sit on core 1, so an async delete can land in the middle
// of sendAnimation() (or a malloc) and leave the master wedged or panicking —
// that's what made sleep_now silently kill the master whenever the loop was
// actually running. Instead ask it to stop and wait for it to leave the loop.
void MessageHandler::stopAnimationLoop() {
    if (animationLoopHandle == NULL) return;
    animationLoopStop = true;
    for (int i = 0; i < 100 && animationLoopHandle != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (animationLoopHandle != NULL) { // wedged in a send — last resort
        ESP_LOGW("MSG", "animation loop did not exit in 1s, deleting");
        vTaskDelete(animationLoopHandle);
        animationLoopHandle = NULL;
    }
    animationLoopStop = false;
}

void MessageHandler::stopAllAnimations() {
    // deliberately does not clear animationLoopEnabled: the sleep paths call
    // this every night and ambient has to come back at wake. Only the explicit
    // user-facing stops clear it, via setAnimationLoopEnabled(false).
    stopAnimationLoop();
    stopWave();
    stopDarkroomTask();
    viewActive = false;
    ESP_LOGI("MSG", "Stopping all animations");
    // zero-initialised: the params ride along to every client, and garbage in
    // startTime made clients schedule the OFF absurdly far out and never darken
    message_animation stopAnimation{};
    stopAnimation.animationType = OFF;
    // a broadcast has no ack, and a lamp that missed the one OFF played on
    for (int i = 0; i < 3; i++) {
        if (i > 0) vTaskDelay(pdMS_TO_TICKS(100));
        sendAnimation(stopAnimation, -1);
    }
    ledInstance->setAnimation(stopAnimation);
}

void MessageHandler::startDarkroomTask() {
    stopDarkroomTask();
    darkroomStop = false;
    xTaskCreatePinnedToCore(runDarkroomTaskWrapper, "runDarkroom", 10000, this, 2, &darkroomHandle, 0);
}

// It ran until the next save on the darkroom page: no stop, and the music only
// interleaved with it. Asked to stop, it leaves at the next slice, never mid-send.
void MessageHandler::stopDarkroomTask() {
    if (darkroomHandle == NULL) return;
    darkroomStop = true;
    for (int i = 0; i < 100 && darkroomHandle != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (darkroomHandle != NULL) {   // wedged in a send
        vTaskDelete(darkroomHandle);
        darkroomHandle = NULL;
    }
    darkroomStop = false;
}
void MessageHandler::runDarkroomTaskWrapper(void *pvParameters) {
    MessageHandler *messageHandlerInstance = (MessageHandler *)pvParameters;
    messageHandlerInstance->runDarkroomTask();
}
void MessageHandler::runDarkroomTask() {
    while (!darkroomStop) {
        message_animation darkroomStrobe = ledInstance->createFlash(esp_timer_get_time() + 100000, 150, 1, 255, 0, 255);
        sendAnimation(darkroomStrobe, -1);
        vTaskDelay(200 / portTICK_PERIOD_MS);
        if (darkroomStop) break;
        int nextBlink = random(darkroomParams.strobeMin, darkroomParams.strobeMax);
        message_animation darkroomCandle = ledInstance->createCandle(esp_timer_get_time() + 100000 + 150, nextBlink * 1000, 255, 255, darkroomParams.redlightMax);
        sendAnimation(darkroomCandle, -1);
        for (int waited = 0; waited < nextBlink * 1000 && !darkroomStop; waited += 50) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
    darkroomStop = false;
    darkroomHandle = NULL;
    vTaskDelete(NULL);
}

void MessageHandler::sendLogMessage(const char* text) {
    message_data msg;
    msg.messageType = MSG_LOG;
    memcpy(msg.targetAddress, logDeviceAddress, 6);
    strncpy(msg.payload.log.text, text, sizeof(msg.payload.log.text) - 1);
    msg.payload.log.text[sizeof(msg.payload.log.text) - 1] = '\0';

    addPeer(logDeviceAddress);
    esp_now_send(logDeviceAddress, (uint8_t*)&msg, sizeof(msg));
    removePeer(logDeviceAddress);
}
#endif