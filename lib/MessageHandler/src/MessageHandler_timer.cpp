#if DEVICE_MODE == MASTER
#include "MessageHandler.h"
#include "Arduino.h"
#include "esp_now.h"
#include "WiFi.h"


void MessageHandler::startTimerSyncTask() {
    if (timerSyncHandle == NULL)
        {

            xTaskCreatePinnedToCore(runTimerSyncWrapper, "runTimerSync", 10000, this, 2, &timerSyncHandle, 1);
        }
}
void MessageHandler::startClapSyncTask() {
    if (clapSyncHandle == NULL)
        {
            xTaskCreatePinnedToCore(runClapSyncWrapper, "runClapSync", 10000, this, 2, &clapSyncHandle, 1);
        }
}

void MessageHandler::startAllTimerSyncTask() {
    ESP_LOGI("TIMER", "Starting all timer sync task");
    if (allTimerSyncHandle == NULL)
        {
            xTaskCreatePinnedToCore(runAllTimerSyncWrapper, "runAllTimerSync", 10000, this, 2, &allTimerSyncHandle, 1);
        }
}

// A slot is only meaningful for the length of one sync — a few hundred ms — so
// anything held far longer belongs to a task that was deleted between its
// acquire and its release. There are only eight, and once they are all leaked
// every sync sends lastDelay = 0, which every client and the emitter reject:
// they need a measured delay to form a sample. So the whole fleet silently stops
// being able to sync, keeps whatever offset it last had, and reports chirp
// arrivals hundreds of seconds out. The old code logged "No free TX slot" via
// ESP_LOGW, invisible at CORE_DEBUG_LEVEL=0, and carried on regardless.
#define TX_SLOT_STALE_MS 10000
// A resync sends until the board confirms; these bound one that never does.
// The client needs 11 packets in a row, so a healthy board stops near 12.
#define RESYNC_MAX_PACKETS 100
#define RESYNC_GIVE_UP     6     // consecutive packets the radio could not deliver

int MessageHandler::acquireTxSlot(const uint8_t *mac) {
    int slot = -1;
    int reclaimed = 0;
    unsigned long nowMs = millis();
    portENTER_CRITICAL(&txSlotsMux);
    for (int i = 0; i < TX_SLOT_COUNT; i++) {
        if (txSlots[i].inUse && (nowMs - txSlots[i].acquiredAt) > TX_SLOT_STALE_MS) {
            txSlots[i].inUse = false;   // its owner is long gone
            reclaimed++;
        }
    }
    for (int i = 0; i < TX_SLOT_COUNT; i++) {
        if (!txSlots[i].inUse) {
            memcpy(txSlots[i].mac, mac, 6);
            txSlots[i].sendTime = 0;
            txSlots[i].lastDelay = 0;
            txSlots[i].inUse = true;
            txSlots[i].acquiredAt = nowMs;
            slot = i;
            break;
        }
    }
    portEXIT_CRITICAL(&txSlotsMux);
    if (reclaimed > 0) {
        LOG_I("TIMER", "reclaimed %d stale TX slot(s)", reclaimed);
    }
    if (slot < 0) {
        LOG_I("TIMER", "no free TX slot — this sync will send lastDelay 0 and be rejected");
    }
    return slot;
}

void MessageHandler::releaseTxSlot(int slot) {
    if (slot >= 0 && slot < TX_SLOT_COUNT) {
        txSlots[slot].inUse = false;
    }
}

void MessageHandler::recordTxDelay(const uint8_t *mac) {
    unsigned long long now = esp_timer_get_time();
    for (int i = 0; i < TX_SLOT_COUNT; i++) {
        if (txSlots[i].inUse && txSlots[i].sendTime != 0 && memcmp(txSlots[i].mac, mac, 6) == 0) {
            txSlots[i].lastDelay = (int)(now - txSlots[i].sendTime);
            txSlots[i].sendTime = 0; // consumed, one measurement per send
            return;
        }
    }
}

// lastDelay is uint16 on the wire, 0 tells the device to skip the sample
static uint16_t clampTxDelay(int delay) {
    return (delay > 0 && delay < 60000) ? (uint16_t)delay : 0;
}

// Serial resync, one board at a time.
//
// This was a pool of five parallel workers, and the parallelism was actively
// harmful. Measured on a client, five concurrent workers doubled the mean TX
// delay (2768 -> 5584 us) and pushed the maximum to 26 ms, so 43% of samples
// exceeded the 6 ms a client is willing to trust, against 9% when syncing one
// board at a time. That is not just slower to converge: the TX delay is the
// correction applied to the offset, so contention biases the clock the sync
// produces. Five radios' worth of traffic through one radio bought nothing.
//
// Going serial also removes the machinery that went with it — a worker task per
// board, and a wait loop on eTaskGetState of handles whose tasks had already
// deleted themselves, which could read freed memory and hang the caller for
// ever. That hang is what left chirp bursts wedged and silent.
void MessageHandler::runFastResyncAll() {
    int total = 0;
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(getItemFromAddressList(i).address, emptyAddress, 6) == 0) break;
        total++;
    }
    LOG_I("TIMER", "resync starting, %d board(s), one at a time", total);
    for (int i = 0; i < total; i++) {
        runTimerSyncAt(i);
    }
    LOG_I("TIMER", "resync done");
}

void MessageHandler::startFastResyncTask() {
    if (fastResyncHandle != NULL) {
        return;
    }
    if (distCalHandle != NULL) {
        // a calibration resyncs its own batches through runTimerSyncAt too
        LOG_I("TIMER", "resync refused, a calibration is running");
        return;
    }
    stopAnimationLoop();
    xTaskCreatePinnedToCore([](void* pv) {
        MessageHandler* self = (MessageHandler*)pv;
        self->runFastResyncAll();
        self->fastResyncHandle = NULL;
        self->resumeAnimationLoop();
        vTaskDelete(NULL);
    }, "fastResync", 4096, this, 2, &fastResyncHandle, 1);
}

void MessageHandler::startBroadcastSettleTask() {
    xTaskCreatePinnedToCore(broadcastSettleWrapper, "broadcastSettle", 4000, this, 2, NULL, 1);
}

void MessageHandler::broadcastSettleWrapper(void* pv) {
    MessageHandler* self = (MessageHandler*)pv;
    self->runBroadcastSettle();
}

void MessageHandler::runBroadcastSettle() {
    // If address list is empty (e.g. after reset), wait for clients to announce first
    if (memcmp(addressList[0].address, emptyAddress, 6) == 0) {
        ESP_LOGI("TIMER", "Address list empty, waiting 10s for clients to announce before settle");
        vTaskDelay(10000 / portTICK_PERIOD_MS);
    }
    ESP_LOGI("TIMER", "Unicast settle: sending timer to each known client");

    message_data msg;
    msg.messageType = MSG_TIMER;
    message_timer t;
    t.counter = 0;
    t.lastDelay = 0;
    t.reset = false;
    t.addressId = -1;

    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) break;
        t.sendTime = esp_timer_get_time();
        memcpy(&msg.payload.timer, &t, sizeof(t));
        memcpy(msg.targetAddress, addressList[i].address, 6);
        addPeer(addressList[i].address);
        esp_now_send(addressList[i].address, (uint8_t*)&msg, ESPNOW_CLIENT_COMPAT_SIZE);
        removePeer(addressList[i].address);
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }

    ESP_LOGI("TIMER", "Unicast settle done, waiting for announces to clear");
    vTaskDelay(3000 / portTICK_PERIOD_MS);

    ESP_LOGI("TIMER", "Starting full timer sync");
    startAllTimerSyncTask();
    vTaskDelete(NULL);
}
void MessageHandler::runTimerSyncWrapper(void *pvParameters) {
    MessageHandler *messageHandlerInstance = (MessageHandler *)pvParameters;
    messageHandlerInstance->runTimerSync();
}
void MessageHandler::runClapSyncWrapper(void *pvParameters) {
    MessageHandler *messageHandlerInstance = (MessageHandler *)pvParameters;
    messageHandlerInstance->runClapSync();
}

void MessageHandler::runAllTimerSyncWrapper(void *pvParameters) {
    MessageHandler *messageHandlerInstance = (MessageHandler *)pvParameters;
    messageHandlerInstance->setAddressListInactive();
    int numAdresses = 0;
    for (int j = 0; j < 3; j++) {
        numAdresses = 0;
        for (int i = 0; i < NUM_DEVICES; i++) {
            if (memcmp(messageHandlerInstance->getItemFromAddressList(i).address, messageHandlerInstance->emptyAddress, 6) == 0) {
                break;
            }
            else {
                numAdresses++;
            }
            activeStatus status = messageHandlerInstance->getActiveStatus(i);
            if (status == INACTIVE) {
                messageHandlerInstance->setCurrentTimerIndex(i);
                messageHandlerInstance->setTimerReset(true);
                messageHandlerInstance->runTimerSync();
            }
        }
    }
    {
        int active = 0;
        for (int i = 0; i < numAdresses; i++) {
            if (messageHandlerInstance->getActiveStatus(i) == ACTIVE) active++;
        }
        LOG_I("SYNC", "sync finished: %d of %d board(s) active", active, numAdresses);
    }
    if (numAdresses > 0) {
        messageHandlerInstance->resumeAnimationLoop();
    }
    messageHandlerInstance->allTimerSyncHandle = NULL;
    messageHandlerInstance->servicePendingAnnounce();
    vTaskDelete(NULL);
}

void MessageHandler::runClapSync() {
    ESP_LOGI("CLAP", "Starting clap sync");
    message_data messageData;
    messageData.messageType = MSG_COMMAND;
    messageData.payload.command.commandType = CMD_MESSAGE;
    memcpy(messageData.targetAddress, clapDeviceAddress, 6);
    setSettingClapSync(true);
    TickType_t lastWakeTime = xTaskGetTickCount();
    int delayAverage = 0;
    addPeer(clapDeviceAddress);
    for (int i = 0; i < 11; i++) {
        if (i > 0) {
            delayAverage += getLastDelay();
        }
        lastWakeTime = xTaskGetTickCount();
         setLastSendTime(esp_timer_get_time());
        esp_now_send(clapDeviceAddress, (uint8_t *) &messageData, ESPNOW_CLIENT_COMPAT_SIZE);
         vTaskDelayUntil(&lastWakeTime, TIMER_FREQUENCY/portTICK_PERIOD_MS);
    }
    removePeer(clapDeviceAddress);
    delayAverage /= 10;
    setClapDeviceDelay(delayAverage / 2);
    clapDelayMeasured = true;   // even if it rounded to 0 — 0 is a valid delay
    ESP_LOGI("CLAP", "Clap device delay set to %d", getClapDeviceDelay());

    // Send MSG_TIMER to chirp device for clock offset sync.
    // Does not expect MSG_GOT_TIMER, chirp device accumulates offset silently.
    runClapDeviceTimerSync();

    ESP_LOGI("CLAP", "Clap sync finished");
    clapSyncHandle = NULL;
    vTaskDelete(NULL);
}



bool MessageHandler::runClapDeviceTimerSync() {
    if (!clapDelayMeasured) {
        // Never completed a delay sync, so there is no timebase to refresh yet
        LOG_I("CLAP", "emitter delay not measured yet, cannot sync its clock");
        return false;
    }
    const unsigned long before = clapDeviceSyncedAt;
    ESP_LOGI("CLAP", "Starting chirp device timer sync");
    addPeer(clapDeviceAddress);
    {
        message_data timerData;
        timerData.messageType = MSG_TIMER;
        memcpy(timerData.targetAddress, clapDeviceAddress, 6);
        message_timer t = {};
        t.addressId = -1;
        int txSlot = acquireTxSlot(clapDeviceAddress);
        TickType_t wake = xTaskGetTickCount();
        // TIMER_ARRAY_COUNT + 5 left no margin: the device needs 10 samples and
        // only counts a packet whose predecessor was measured, so a couple of
        // losses meant it never synced and its emission stamps stayed in its own
        // uptime domain — off by the master's whole uptime.
        for (int i = 0; i < TIMER_ARRAY_COUNT * 3; i++) {
            wake = xTaskGetTickCount();
            t.counter   = i;
            t.lastDelay = (txSlot >= 0) ? clampTxDelay(txSlots[txSlot].lastDelay) : 0;
            t.reset     = (i == 0);
            t.sendTime  = esp_timer_get_time();
            memcpy(&timerData.payload.timer, &t, sizeof(t));
            // Only open a new measurement once the previous one has been
            // consumed. Overwriting sendTime with a callback still outstanding
            // credited that callback to the newer send, which is where the
            // impossible 66 us readings came from — far too fast for an ACKed
            // unicast. A packet sent while one is pending carries the previous
            // delay rather than inventing a new one.
            if (txSlot >= 0 && txSlots[txSlot].sendTime == 0) txSlots[txSlot].sendTime = t.sendTime;
            esp_now_send(clapDeviceAddress, (uint8_t*)&timerData, ESPNOW_CLIENT_COMPAT_SIZE);
            vTaskDelayUntil(&wake, TIMER_FREQUENCY / portTICK_PERIOD_MS);
        }
        releaseTxSlot(txSlot);
    }
    removePeer(clapDeviceAddress);

    // Wait for the emitter to confirm. It only confirms on a completed sync, so
    // this distinguishes "offset refreshed against this master" from "packets
    // went out and nothing came of it".
    for (int i = 0; i < 40 && clapDeviceSyncedAt == before; i++) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }
    bool confirmed = (clapDeviceSyncedAt != before);
    LOG_I("CLAP", "emitter clock sync %s", confirmed ? "confirmed" : "NOT CONFIRMED");
    return confirmed;
}

bool MessageHandler::runTimerSyncAt(int index) {
    // Race-free version for the resyncs, index passed directly, not via the
    // shared state the announce path also writes.
    //
    // Sends until the board confirms — which is also when it blinks green — and
    // gives up on one whose packets stop being delivered. A fixed 30 packets
    // stopped whether or not the board was done: a slow one kept its previous
    // offset, showed nothing, and was marked ACTIVE regardless, so its chirp
    // detections were timed against a stale clock with no trace of why.
    message_timer timerMessage;
    message_data messageData;
    messageData.messageType = MSG_TIMER;

    addPeer(addressList[index].address);
    resyncConfirmed = false;
    resyncIndex = index;

    int txSlot = acquireTxSlot(addressList[index].address);
    int sent = 0;
    int undelivered = 0;
    TickType_t lastWakeTime = xTaskGetTickCount();
    while (!resyncConfirmed && sent < RESYNC_MAX_PACKETS && undelivered < RESYNC_GIVE_UP) {
        lastWakeTime = xTaskGetTickCount();
        // a delivered packet has its measurement consumed by the send callback
        if (txSlot >= 0 && sent > 0 && txSlots[txSlot].sendTime != 0) undelivered++;
        else undelivered = 0;
        timerMessage.counter   = sent;
        timerMessage.lastDelay = (txSlot >= 0) ? clampTxDelay(txSlots[txSlot].lastDelay) : 0;
        timerMessage.reset     = (sent == 0);
        timerMessage.addressId = index;
        timerMessage.sendTime  = esp_timer_get_time();
        memcpy(&messageData.payload.timer, &timerMessage, sizeof(timerMessage));
        if (txSlot >= 0) txSlots[txSlot].sendTime = timerMessage.sendTime;
        esp_now_send(addressList[index].address, (uint8_t*)&messageData, ESPNOW_CLIENT_COMPAT_SIZE);
        sent++;
        vTaskDelayUntil(&lastWakeTime, TIMER_FREQUENCY / portTICK_PERIOD_MS);
    }
    releaseTxSlot(txSlot);
    resyncIndex = -1;

    removePeer(addressList[index].address);
    // a confirmation marks the board active where it arrives, in handleReceive
    if (!resyncConfirmed) {
        LOG_I("SYNC", "board %d did not confirm the resync after %d packets%s", index, sent,
              undelivered >= RESYNC_GIVE_UP ? ", radio stopped delivering" : "");
        setUnavailable(index);
    }
    return resyncConfirmed;
}

void MessageHandler::runTimerSync() {
    message_timer timerMessage;
    message_data messageData;
    messageData.messageType = MSG_TIMER;
    {
        int idx = getCurrentTimerIndex();
        if (idx > -1) {
            LOG_I("SYNC", "syncing board %d (%02x:%02x:%02x:%02x:%02x:%02x)", idx,
                     addressList[idx].address[0], addressList[idx].address[1],
                     addressList[idx].address[2], addressList[idx].address[3],
                     addressList[idx].address[4], addressList[idx].address[5]);
        } else {
            LOG_I("SYNC", "syncing by broadcast (no target index)");
        }
    }
    setSettingTimer(true);
    setTimerCounter(0);
    setLastTimerCounter();
    int timerIndex  = getCurrentTimerIndex();
    TickType_t lastWakeTime = xTaskGetTickCount();

    if (timerIndex > -1) {
        addPeer(addressList[timerIndex].address);
        //setCommand(messageData, addressList[timerIndex].address);
    }
    else {
    }
    unsigned long long lastTick = 0;
    int txSlot = acquireTxSlot(timerIndex > -1 ? addressList[timerIndex].address : broadcastAddress);
    while (getSettingTimer() == true) {
        lastWakeTime = xTaskGetTickCount();
        timerMessage.counter = incrementTimerCounter();
        timerMessage.lastDelay = (txSlot >= 0) ? clampTxDelay(txSlots[txSlot].lastDelay) : getLastDelay();
        timerMessage.reset = getTimerReset();
        timerMessage.addressId = getCurrentTimerIndex();
        timerMessage.sendTime = esp_timer_get_time();
        memcpy(&messageData.payload.timer, &timerMessage, sizeof(timerMessage));
        setLastSendTime(timerMessage.sendTime);
        if (txSlot >= 0) txSlots[txSlot].sendTime = timerMessage.sendTime;
        if (timerIndex == -1) {
            esp_now_send(broadcastAddress, (uint8_t *) &messageData, ESPNOW_CLIENT_COMPAT_SIZE);
        }
        else if (timerIndex > -1) {
            esp_now_send(addressList[timerIndex].address, (uint8_t *) &messageData, ESPNOW_CLIENT_COMPAT_SIZE);
            if (!esp_now_is_peer_exist(addressList[timerIndex].address)) {
            }
        }

        if ((getLastTimerCounter() < getTimerCounter()-5 || getTimerCounter() > 100)   && timerIndex > -1) {
            setUnavailable(getCurrentTimerIndex());
            removePeer(addressList[timerIndex].address);
            setSettingTimer(false);
            LOG_I("SYNC", "board %d never answered — gave up after %d packets (last ack'd counter %d), marking unavailable",
                     timerIndex, getTimerCounter(), getLastTimerCounter());
        }

        //ESP_LOGI("TIMER", "TIMER %d SENT AT %llu - exact difference %llu", timerMessage.counter, timerMessage.sendTime, timerMessage.sendTime-lastTick);
        //ESP_LOGI("TIMER", "Last Delay was %d", timerMessage.lastDelay);
        lastTick = timerMessage.sendTime;
         vTaskDelayUntil(&lastWakeTime, TIMER_FREQUENCY/portTICK_PERIOD_MS);
    }
    releaseTxSlot(txSlot);
    if (getSettingTimer() == false)   {
        if (!esp_now_is_peer_exist(addressList[timerIndex].address)) {
        }
        removePeer(addressList[timerIndex].address);
        if (addressList[timerIndex].active == INACTIVE) {
            addressList[timerIndex].active = ACTIVE;
            addressList[timerIndex].lastUpdateTime = millis();
        }
        resumeAnimationLoop();
        // runTimerSync() runs two ways: as its own task (single-board "sync",
        // tracked by timerSyncHandle -> self-delete is correct) or as a plain
        // synchronous call from runAllTimerSyncWrapper's per-device loop ("sync
        // all" -> we're running as allTimerSyncHandle's task here, and have no
        // business touching timerSyncHandle at all). The old else-if deleted
        // whatever timerSyncHandle happened to hold — including a stale handle
        // from an earlier sync, or a genuinely still-running unrelated task —
        // on every single device "sync all" processed, which is why a stuck
        // handle could make every future "sync all" click silently misbehave.
        if (xTaskGetCurrentTaskHandle() == timerSyncHandle) {
            timerSyncHandle = NULL;
            // clear the handle first: servicePendingAnnounce starts a new sync
            // task and would otherwise see this one as still running
            servicePendingAnnounce();
            vTaskDelete(NULL);
        }
    }

}

void MessageHandler::setAddressListInactive() {
    for (int i = 0; i < NUM_DEVICES; i++) {
        if (memcmp(addressList[i].address, emptyAddress, 6) == 0) {
            break;
        }
        else {
            addressList[i].active = INACTIVE;
            addressList[i].batteryPercentage = 0;
            addressList[i].lastUpdateTime = 0;
        }
    }
}

static void clearAddressEntry(client_address &a) {
    memset(a.address, 0, 6);
    a.id = 0;
    a.xPos = 0; a.yPos = 0; a.zPos = 0;
    a.timerOffset = 0;
    a.delay = 0;
    a.active = INACTIVE;
    a.batteryPercentage = 0;
    a.tries = 0;
    a.distanceFromCenter = 0;
    a.lastUpdateTime = 0;
    a.timerQuerySendTime = 0;
}

// Removes one board and compacts the array — every consumer (sync, timer test,
// get_address_list) scans from 0 and stops at the first empty slot, so a hole
// in the middle would hide every board after it.
bool MessageHandler::removeDeviceAt(int index) {
    if (index < 0 || index >= NUM_DEVICES) return false;
    int count = 0;
    while (count < NUM_DEVICES && memcmp(addressList[count].address, emptyAddress, 6) != 0) count++;
    if (index >= count) return false;
    for (int i = index; i < count - 1; i++) {
        addressList[i] = addressList[i + 1];
    }
    clearAddressEntry(addressList[count - 1]);
    writeStructsToFile(addressList, NUM_DEVICES, "/clientAddress");
    return true;
}

void MessageHandler::removeAllDevices() {
    for (int i = 0; i < NUM_CLIENTS; i++) {
        clearAddressEntry(addressList[i]);
    }
    if (LittleFS.exists("/clientAddress")) LittleFS.remove("/clientAddress");
}

#endif