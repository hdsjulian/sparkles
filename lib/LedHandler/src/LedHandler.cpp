// Candle light effect: flickers around a HSV value, fades in and out

#include "LedHandler.h"

LedHandler::LedHandler()
{
    configMutex = xSemaphoreCreateMutex();
    if (configMutex == NULL) {
    }
    ledQueue = xQueueCreate(512, sizeof(message_animation)); // Ensure the queue is created
    if (ledQueue == NULL) {
    }
    midiNoteTableMutex = xSemaphoreCreateMutex();
    if (midiNoteTableMutex == NULL) {
    }
}

void LedHandler::setup()
{

    ledcAttach(LEDPINRED1, LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
    
    ledcAttach(LEDPINBLUE1, LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
    
    ledcAttach(LEDPINGREEN1, LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
    ledcAttach(LEDPINRED2, LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
    ledcAttach(LEDPINGREEN2, LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
    ledcAttach(LEDPINBLUE2, LEDC_BASE_FREQ, LEDC_TIMER_12_BIT);
    
    ledsOff();
    startLedTask();
}


void LedHandler::ledsOff() {
    ledcWrite(LEDPINRED1, 0);
    ledcWrite(LEDPINGREEN1, 0);
    ledcWrite(LEDPINBLUE1, 0);
    ledcWrite(LEDPINRED2, 0);
    ledcWrite(LEDPINGREEN2, 0);
    ledcWrite(LEDPINBLUE2, 0);
  
}

void LedHandler:: writeLeds(CRGB color) {
    //ESP_LOGI("LED", "writing leds %d, %d, %d ", (int)rgb[0],(int)rgb[1], (int)rgb[2]);
    ledcWrite(LEDPINRED1, color.r);
    ledcWrite(LEDPINGREEN1, color.g);
    ledcWrite(LEDPINBLUE1, color.b);
    ledcWrite(LEDPINRED2, color.r);
    ledcWrite(LEDPINGREEN2, color.g);
    ledcWrite(LEDPINBLUE2, color.b);

}

void LedHandler::startLedTask()
{
    if (ledTaskHandle != NULL) return; // one for the board's lifetime
    xTaskCreatePinnedToCore(ledTaskWrapper, "ledTask", 10000, this, 2, &ledTaskHandle, 1);
}

void LedHandler::ledTaskWrapper(void *pvParameters)
{

    LedHandler *LedHandlerInstance = (LedHandler *)pvParameters;
    LedHandlerInstance->ledTask();
}
// The one task at the leds. It runs one animation at a time, inside itself:
// every wait in an animation is overridden(), which gives way as soon as
// anything new arrives, and the next one starts here. No animation has a task
// of its own, so nothing is ever deleted and nothing is left running.
void LedHandler::ledTask()
{
    message_animation animationData;
    while (true)
    {
        ledsOff();
        setCurrentAnimation(OFF);
        if (pauseRequested) {
            clearMidiNotes();
            setSustain(false); // the pedal is up by morning
            paused = true;
            while (pauseRequested) vTaskDelay(pdMS_TO_TICKS(20));
            paused = false;
            continue;
        }
        if (xQueueReceive(ledQueue, &animationData, portMAX_DELAY) != pdTRUE) continue;
        if (pauseRequested || takeSustain(animationData)) continue;
        setAnimation(animationData);
        setCurrentAnimation(animationData.animationType);
        switch (animationData.animationType) {
            case BLINK:
            case BATTERY_BLINK:      runBlink(); break;
            case STROBE:             runStrobe(); break;
            case SYNC_ASYNC_BLINK:   runSyncAsyncBlink(); break;
            case CANDLE:             runCandle(); break;
            case BREATH:             runBreath(); break;
            case BIOLUMINESCENCE:    runBioluminescence(); break;
            case HEARTH:             runHearth(); break;
            case BACKGROUND_SHIMMER: runBackgroundShimmer(); break;
            case MIDI:               runMidi(); break;
            default:                 break; // OFF and anything unknown: dark
        }
    }
}

// Every wait inside an animation. Waits up to ms and returns true once
// something new has arrived: the animation returns, and the ledTask takes it
// from the queue and starts it. Shimmer and MIDI pass frame: a frame of their
// own stream is taken into it instead, and gotFrame set.
bool LedHandler::overridden(uint32_t ms, message_animation* frame, bool* gotFrame) {
    if (gotFrame) *gotFrame = false;
    const TickType_t until = xTaskGetTickCount() + pdMS_TO_TICKS(ms);
    while (!pauseRequested) {
        const TickType_t now = xTaskGetTickCount();
        const TickType_t left = (int32_t)(until - now) > 0 ? until - now : 0;
        message_animation next;
        if (xQueuePeek(ledQueue, &next, left) != pdTRUE) return false;
        if (takeSustain(next)) {
            xQueueReceive(ledQueue, &next, 0);
            continue;
        }
        const animationEnum running = getCurrentAnimation();
        if (frame != nullptr && next.animationType == running) {
            *frame = next; // the peeked copy: pauseAnimations may reset the queue between peek and receive
            xQueueReceive(ledQueue, &next, 0);
            *gotFrame = true;
            return false;
        }
        // while notes sound, shimmer frames are dropped
        if (running == MIDI && next.animationType == BACKGROUND_SHIMMER) {
            xQueueReceive(ledQueue, &next, 0);
            continue;
        }
        return true;
    }
    return true;
}

// The sustain pedal is no animation, it only changes how notes decay
bool LedHandler::takeSustain(message_animation& animationData) {
    if (animationData.animationType != MIDI || animationData.animationParams.midi.instrument != INSTRUMENT_CC) return false;
    if (animationData.animationParams.midi.note == 64) {
        if (animationData.animationParams.midi.velocity == 127) {
            setSustain(true);
        }
        else if (animationData.animationParams.midi.velocity == 0) {
            setSustain(false);
            clearMidiNotes(); // released, the held notes end
        }
    }
    return true;
}

void LedHandler::addMidiNote(message_animation& animationData) {
    if (animationData.animationParams.midi.instrument == INSTRUMENT_MIC) {
        addToMidiTable(micNoteTableArray, animationData, getCurrentPosition());
    }
    else if (animationData.animationParams.midi.instrument == INSTRUMENT_KEYBOARD) {
        addToMidiTable(midiNoteTableArray, animationData, getCurrentPosition());
    }
}

void LedHandler::clearMidiNotes() {
    if (xSemaphoreTake(midiNoteTableMutex, portMAX_DELAY) == pdTRUE) {
        for (int i = 0; i < OCTAVESONKEYBOARD; i++) {
            midiNoteTableArray[i] = {};
            micNoteTableArray[i] = {};
        }
        xSemaphoreGive(midiNoteTableMutex);
    }
}

void LedHandler::runBlink() {
    message_animation animation = getAnimation();
    float hue = animation.animationParams.blink.hue;
    float saturation = animation.animationParams.blink.saturation;
    float value = animation.animationParams.blink.brightness;
    CRGB color = CHSV(hue, saturation, value);
    unsigned long long masterStartTime = animation.animationParams.blink.startTime;

    setMicrosUntilStart(masterStartTime);
    if (microsUntilStart < 0) {
        setMicrosUntilStart(100);
    }
    if (overridden(10)) return;
    if (getMicrosUntilStart() > 0) {
        if (overridden(getMicrosUntilStart() / 1000)) return;
    }

    for (int i = 0; i < animation.animationParams.blink.repetitions; i++) {
        writeLeds(color);
        if (overridden(animation.animationParams.blink.duration)) return;
        ledsOff();
        if (overridden(animation.animationParams.blink.duration)) return;
    }
}

void LedHandler::runStrobe() {
    message_animation animation = getAnimation();
    unsigned long long masterStartTime = animation.animationParams.strobe.startTime;
    setMicrosUntilStart(masterStartTime);
    if (getMicrosUntilStart() > 0) {
        ledsOff();
        if (overridden(getMicrosUntilStart() / 1000)) return;
    }
    unsigned long long strobeDurationMicros = animation.animationParams.strobe.duration * 1000ULL;
    unsigned long long strobeEndTime = micros() + strobeDurationMicros;

    float rgb[3];
    while (micros() < strobeEndTime) {
        CRGB color = CHSV(animation.animationParams.strobe.hue, animation.animationParams.strobe.saturation, animation.animationParams.strobe.brightness);
        writeLeds(color);
        if (overridden(1000 / animation.animationParams.strobe.frequency)) return;
        ledsOff();
        if (overridden(1000 / animation.animationParams.strobe.frequency)) return;
    }
}

void LedHandler::runSyncAsyncBlink() {
    message_animation animation = getAnimation();
    float hue = animation.animationParams.syncAsyncBlink.hue;
    float saturation = animation.animationParams.syncAsyncBlink.saturation;
    float value = animation.animationParams.syncAsyncBlink.brightness;
    int repetitions = animation.animationParams.syncAsyncBlink.repetitions;
    int animationReps = animation.animationParams.syncAsyncBlink.animationReps;
    int spreadTime = animation.animationParams.syncAsyncBlink.spreadTime;
    int blinkDuration = animation.animationParams.syncAsyncBlink.blinkDuration;
    int pause = animation.animationParams.syncAsyncBlink.pause;
    uint8_t baseFraction = animation.animationParams.syncAsyncBlink.fraction;

    if (baseFraction < 1) baseFraction = 1; // Prevent division/modulo by zero
    unsigned long long masterStartTime = animation.animationParams.syncAsyncBlink.startTime;
    setMicrosUntilStart(masterStartTime);
    if (overridden(1000)) return;
    // Calculate fraction based on lamp position and modulo of baseFraction
    int lampPosition = getCurrentPosition();
    uint8_t fraction = (lampPosition % baseFraction) + 1; // Ensure nonzero fraction
    if (getMicrosUntilStart() > 0) {
        ledsOff();
        if (overridden(getMicrosUntilStart() / 1000)) return;
    }

    float rgb[3];
    // Ensure repetitions is at least 2
    if (repetitions < 2) { repetitions = 2; }
    int divisor = repetitions / 2;
    if (divisor < 1) { divisor = 1; }
    if (animationReps < 1) return;
    hue = std::min(std::max(hue, 20.0f), 50.0f);         // Warm yellow/orange
    saturation = std::max(saturation, 220.0f);           // Ensure deeper, vivid color
    for (int i = 0; i < animationReps; i++) {
        for (int j = 0; j < repetitions; j++) {

            // Subsequent repetitions: wave effect
            if (j == 0) {
                float brightness = value;
                if (candleLight(blinkDuration, hue, saturation, brightness)) return;
                ledsOff();

                // no pre-delay for center
            } else if (j <= divisor) {
                // Pre-delay before blink to create wave lead
                if (overridden(spreadTime / divisor * fraction * j)) return;
                float brightness = value * (1 - (float)j / divisor);
                if (candleLight(blinkDuration, hue, saturation, brightness)) return;
                ledsOff();
            } else {
                // Pre-delay before blink to create wave tail
                if (overridden(spreadTime / divisor * fraction * (repetitions - j))) return;
                float brightness = value * (1 - (float)(repetitions - j) / divisor);
                if (candleLight(blinkDuration, hue, saturation, brightness)) return;
                ledsOff();
            }
            if (overridden(pause)) return;
        }
        if (overridden(pause)) return;
    }
}


// Calculates the maximum run time (in ms) for a sync async blink animation
unsigned long long LedHandler::calculateSyncAsyncBlink(message_animation& animationData) {
    const auto& params = animationData.animationParams.syncAsyncBlink;
    int repetitions = params.repetitions;
    int animationReps = params.animationReps;
    int spreadTime = params.spreadTime;
    int blinkDuration = params.blinkDuration;
    int pause = params.pause;
    uint8_t baseFraction = params.fraction;
    if (baseFraction < 1) baseFraction = 1;
    uint8_t fraction = baseFraction; // Use the base fraction for overall runtime
    unsigned long long totalTime = 0;
    int divisor = repetitions / 2;
    if (repetitions < 2) repetitions = 2;
    if (divisor < 1) divisor = 1;
    if (animationReps < 1) return 0;
    for (int i = 0; i < animationReps; i++) {
        for (int j = 0; j < repetitions; j++) {
            totalTime += blinkDuration;
                // Subsequent repetitions: wave effect
            if (j == 0) {
                totalTime += 0;
            } else if (j <= divisor) {
                totalTime += spreadTime / divisor * fraction * j;
            } else {
                totalTime += spreadTime / divisor * fraction * (repetitions - j);
            }
            totalTime += pause;
        }
        totalTime += pause;
    }
    // Add initial delay from runSyncAsyncBlink (vTaskDelay(1000);)
    totalTime = totalTime * 1000 + 1000000ULL;
    if (totalTime > 600000000) { 
        totalTime = 600000000;
    }
    return totalTime;
}

unsigned long long LedHandler::calculateBlinkTime(message_animation& animationData) {
    const auto& params = animationData.animationParams.blink;
    unsigned long long now = esp_timer_get_time();
    unsigned long long microsUntilStart = (params.startTime > now) ? params.startTime - now : 0;
    return (microsUntilStart + params.duration * 2 * params.repetitions);
}

unsigned long long LedHandler::calculateStrobeTime(message_animation& animationData) {
    const auto& params = animationData.animationParams.strobe;
    unsigned long long microsUntilStart = 0;
    if (esp_timer_get_time() < params.startTime) {
        microsUntilStart = params.startTime - esp_timer_get_time();
    }
    // strobeDurationMicros matches runStrobe logic
    unsigned long long strobeDurationMicros = params.duration * 1000ULL;
    return microsUntilStart + strobeDurationMicros;
}



// Helper: apply brightness attenuation based on distance, a straight line from
// full at the centre down to edge (0-1) at maxDist, and edge beyond it
static float applyDistanceAttenuation(float val, float d, float maxDist, float edge) {
    if (maxDist <= 0.0f) return val; // no calibration yet, nothing to fall off over
    if (d < 0.0f) d = 0.0f;
    if (d > maxDist) d = maxDist;
    float factor = 1.0f - (1.0f - edge) * (d / maxDist);
    return val * factor;
}

void LedHandler::runBackgroundShimmer() {
    const uint32_t   frameMs         = 1000 / FPS;
    const int        FADE_STEPS      = 10;
    const uint32_t   FADE_IN_MS      = 50  + (esp_random() % 80);   // 50–130ms
    const uint32_t   FADE_OUT_MS     = 100 + (esp_random() % 150);  // 100–250ms
    const uint32_t   INACTIVITY_MS   = 500;
    const uint32_t   INACTIVITY_FADE_MS = 300;

    message_animation animation = getAnimation();
    float hue        = animation.animationParams.backgroundShimmer.hue;
    float saturation = animation.animationParams.backgroundShimmer.saturation;
    float value      = animation.animationParams.backgroundShimmer.value;

    float flickerValue = value;  // autonomous flicker tracks baseValue
    bool giveWay = false;        // something else arrived, the shimmer ends
    bool firstFrame = true;      // the frame that started it is also the first update

    TickType_t lastUpdateTick = xTaskGetTickCount();

    // Updates waiting out their distance delay, oldest first. A single slot was
    // replaced by every new frame and its deadline pushed back with it, so a board
    // farther away than one frame of sound applied nothing until the stream paused
    const int         PENDING_SIZE = 16;
    message_animation pendingAnimations[PENDING_SIZE];
    TickType_t        pendingApplyAt[PENDING_SIZE];
    int               pendingHead  = 0;
    int               pendingCount = 0;

    auto pushPending = [&](message_animation& upd) {
        uint32_t delayMs = (uint32_t)((getDistanceFromCenter() / getSoundSpeed()) * 1000.0f);
        if (pendingCount == PENDING_SIZE) {
            // full: the oldest is superseded by everything queued behind it
            pendingHead = (pendingHead + 1) % PENDING_SIZE;
            pendingCount--;
        }
        int slot = (pendingHead + pendingCount) % PENDING_SIZE;
        pendingAnimations[slot] = upd;
        pendingApplyAt[slot]    = xTaskGetTickCount() + pdMS_TO_TICKS(delayMs);
        pendingCount++;
    };

    // Fade from current value to targetVal over durationMs.
    // Writes to LEDs each step. Returns true if interrupted by a new frame, in
    // which case *interruptedBy is filled, or by anything else (giveWay).
    auto doFade = [&](float targetVal, uint32_t durationMs,
                      message_animation* interruptedBy) -> bool {
        float startVal  = value;
        float range     = targetVal - startVal;
        for (int i = 1; i <= FADE_STEPS; ++i) {
            message_animation upd;
            bool gotFrame;
            if (overridden(durationMs / FADE_STEPS, &upd, &gotFrame)) {
                giveWay = true;
                return true;
            }
            if (gotFrame) {
                if (interruptedBy) *interruptedBy = upd;
                return true;
            }
            float v = startVal + range * ((float)i / FADE_STEPS);
            if (v < 0) v = 0;
            writeLeds(CHSV(hue, saturation, v));
        }
        value = targetVal;
        return false;
    };

    // Apply an incoming update, handling fade-in and fade-out.
    // Returns true if another update arrived mid-fade (stored in *next).
    auto applyUpdate = [&](message_animation& upd, bool inDelayMode,
                           message_animation* next) -> bool {
        float newHue = upd.animationParams.backgroundShimmer.hue;
        float newSat = upd.animationParams.backgroundShimmer.saturation;
        float newVal = upd.animationParams.backgroundShimmer.value;

        if (!inDelayMode && getDistanceFromCenter() > 0.0f && getUseDistanceSwitch()) {
            newVal = applyDistanceAttenuation(newVal,
                getDistanceFromCenter(), getFalloffDistance(), getDistanceEdge());
        }

        hue = newHue; saturation = newSat;

        if (newVal == 0 && value > 0) {
            // fade out
            bool interrupted = doFade(0, FADE_OUT_MS, next);
            if (!interrupted) value = 0;
            return interrupted;
        } else if (newVal > 0 && value == 0) {
            // fade in
            value = 0;
            bool interrupted = doFade(newVal, FADE_IN_MS, next);
            if (!interrupted) value = newVal;
            return interrupted;
        } else {
            value = newVal;
            flickerValue = newVal;  // re-center flicker on new base
            return false;
        }
    };

    while (true) {
        message_animation newAnimation;
        bool gotUpdate;
        if (firstFrame) {
            newAnimation = animation;
            gotUpdate = true;
            firstFrame = false;
        } else if (overridden(frameMs, &newAnimation, &gotUpdate)) {
            return;
        }

        if (gotUpdate) {
            lastUpdateTick = xTaskGetTickCount();

            bool useDelay = getUseDistanceSwitch()
                         && getDistanceMode() == 1
                         && getDistanceFromCenter() > 0.0f;

            if (useDelay) {
                pushPending(newAnimation);
            } else {
                message_animation interrupted;
                if (applyUpdate(newAnimation, false, &interrupted)) {
                    if (giveWay) return;
                    // interrupted mid-fade — restore interrupted state unless this is a turn-off
                    lastUpdateTick = xTaskGetTickCount();
                    if (newAnimation.animationParams.backgroundShimmer.value > 0) {
                        hue        = interrupted.animationParams.backgroundShimmer.hue;
                        saturation = interrupted.animationParams.backgroundShimmer.saturation;
                        value      = interrupted.animationParams.backgroundShimmer.value;
                        if (getDistanceFromCenter() > 0.0f && getUseDistanceSwitch())
                            value = applyDistanceAttenuation(value, getDistanceFromCenter(), getFalloffDistance(), getDistanceEdge());
                    } else {
                        value = 0;
                    }
                }
            }
        }

        // Apply delayed updates whose time has come, in the order they arrived
        while (pendingCount > 0 && xTaskGetTickCount() >= pendingApplyAt[pendingHead]) {
            message_animation due = pendingAnimations[pendingHead];
            pendingHead = (pendingHead + 1) % PENDING_SIZE;
            pendingCount--;
            message_animation interrupted;
            if (applyUpdate(due, true, &interrupted)) {
                if (giveWay) return;
                // arrived mid-fade, so it waits out its own delay like the rest
                lastUpdateTick = xTaskGetTickCount();
                pushPending(interrupted);
            }
        }

        // Inactivity decay
        if (!gotUpdate && pendingCount == 0 && value > 0) {
            TickType_t now = xTaskGetTickCount();
            if ((now - lastUpdateTick) >= pdMS_TO_TICKS(INACTIVITY_MS)) {
                message_animation interrupted;
                bool interr = doFade(0, INACTIVITY_FADE_MS, &interrupted);
                if (interr) {
                    if (giveWay) return;
                    lastUpdateTick = xTaskGetTickCount();
                    if (getUseDistanceSwitch() && getDistanceMode() == 1 && getDistanceFromCenter() > 0.0f) {
                        // the stream is back, but this board still hears it late
                        pushPending(interrupted);
                    } else {
                        hue        = interrupted.animationParams.backgroundShimmer.hue;
                        saturation = interrupted.animationParams.backgroundShimmer.saturation;
                        value      = interrupted.animationParams.backgroundShimmer.value;
                        if (getDistanceFromCenter() > 0.0f && getUseDistanceSwitch())
                            value = applyDistanceAttenuation(value, getDistanceFromCenter(), getFalloffDistance(), getDistanceEdge());
                    }
                } else {
                    value = 0;
                }
            }
        }

        if (value == 0 && pendingCount == 0) return;
        if (value > 0) {
            // autonomous random-walk flicker around current base value
            float variance = value * 0.10f;
            float step     = variance * 0.3f;
            float delta    = ((float)(esp_random() % 1001) / 1000.0f) * 2.0f * step - step;
            flickerValue  += delta;
            flickerValue   = constrain(flickerValue, value - variance, value + variance);
            writeLeds(CHSV(hue, saturation, (uint8_t)flickerValue));
        }
    }
}



// Never waits: singing and MIDI frames are pushed from the radio's receive
// callback, and a full queue must not hold that up
void LedHandler::pushToAnimationQueue(message_animation& animation)
{   
    if (pauseRequested) return; // asleep, nothing is kept for the morning
    if (xQueueSend(ledQueue, &animation, 0) != pdTRUE) {
        ESP_LOGE("LED", "Failed to send animation to queue");
    }
    else {
    }
}

void placeholder(int octave, int octaveDistance, float distanceFactor, float currentBrightness, float midiDecayFactor, float note) {
    return;
}


void LedHandler::runMidi()
{   
    float brightnessMidi = 0.0;
    float huemodMidi = 0;
    float satmodMidi = 0;
    float brightnessMic = 0.0;
    float huemodMic = 0;
    float satmodMic = 0;
    midiNoteTable localMidiNoteTableArray[OCTAVESONKEYBOARD];
    midiNoteTable localMicNoteTableArray[OCTAVESONKEYBOARD];
    message_animation first = getAnimation();
    addMidiNote(first);
    while (true) {
        int numDevices = getNumDevices();
        if (numDevices <= 0) {
            ESP_LOGE("LED", "No devices found! Aborting runMidi to prevent division by zero.");
            return;
        }
        unsigned long long now = micros();
        unsigned long long realDelta = (lastMidiFrameTime == 0) ? 0 : (now - lastMidiFrameTime);
        lastMidiFrameTime = now;
        float sustainMult = getSustain() ? 0.5f : 1.0f;
        if (xSemaphoreTake(midiNoteTableMutex, portMAX_DELAY) == pdTRUE) {
            for (int i = 0; i < OCTAVESONKEYBOARD; i++) {
                if (midiNoteTableArray[i].velocity == 0) continue;
                midiNoteTableArray[i].effectiveElapsed += (unsigned long long)(realDelta * sustainMult);
                if (midiNoteTableArray[i].effectiveElapsed >= (unsigned long long)getDecayTime(midiNoteTableArray[i].note, midiNoteTableArray[i].velocity)) {
                    midiNoteTableArray[i] = {};
                }
            }
            xSemaphoreGive(midiNoteTableMutex);
        }
        getMidiNoteTableArray(localMidiNoteTableArray, sizeof(localMidiNoteTableArray), INSTRUMENT_KEYBOARD);
        getMidiNoteTableArray(localMicNoteTableArray, sizeof(localMicNoteTableArray), INSTRUMENT_MIC);
        bool brightnessZeroMidi = true;
        bool brightnessZeroMic = true;
        brightnessMidi = 0.0;
        brightnessMic = 0.0;
        // per-note color from the message, stored params only as fallback
        float hueBase = midiHue;
        float satBase = midiSat;
        // Evaluate MIDI table
        for (int i = 0; i < OCTAVESONKEYBOARD; i++) {
            if (localMidiNoteTableArray[i].velocity == 0) {
                continue;
            }
            float midiDecayFactor = calculateMidiDecay(localMidiNoteTableArray[i].effectiveElapsed, localMidiNoteTableArray[i].velocity, localMidiNoteTableArray[i].note);
            if (midiDecayFactor >= 1.0f) continue;
            int note = localMidiNoteTableArray[i].note;
            int velocity = localMidiNoteTableArray[i].velocity;
            float currentBrightness;
            if (testModeActive) {
                currentBrightness = (int)(velocity * (1 - midiDecayFactor));
                huemodMidi = 0;
                satmodMidi = 0;
            } else {
                int octave = (note / OCTAVE) - 1;
                int ledOctave = getOctaveFromPosition(position);
                int octaveDistance = abs((octave % numDevices) - ledOctave);
                float distanceFactor = 0.2 * octaveDistance;
                currentBrightness = (int)(velocity * (1 - midiDecayFactor) * (1 - distanceFactor));
                huemodMidi = -0.02 * octaveDistance;
                satmodMidi = 0.02 * octaveDistance;
            }
            if (currentBrightness > brightnessMidi) {
                brightnessMidi = currentBrightness;
                hueBase = localMidiNoteTableArray[i].hue / 255.0f;
                satBase = localMidiNoteTableArray[i].saturation / 255.0f;
            }
            brightnessZeroMidi = false;
        }
        // Evaluate MIC table
        /*for (int i = 0; i < OCTAVESONKEYBOARD; i++) {
            if (localMicNoteTableArray[i].velocity == 0) continue;

            float micDecayFactor = calculateMidiDecay(localMicNoteTableArray[i].startTime, localMicNoteTableArray[i].velocity, localMicNoteTableArray[i].note);
            if (micDecayFactor == 0.0) continue;
            if (micDecayFactor >= 1.0) {
                localMicNoteTableArray[i].velocity = 0;
                localMicNoteTableArray[i].note = 0;
                localMicNoteTableArray[i].startTime = 0;
            } else {
                int note = localMicNoteTableArray[i].note;
                int velocity = localMicNoteTableArray[i].velocity;
                int octave = (note / OCTAVE) - 1;
                int ledOctave = getOctaveFromPosition(position);
                int octaveDistance = abs((octave % numDevices) - ledOctave);
                float distanceFactor = 0.2 * octaveDistance;
                float currentBrightness = (int)(velocity * (1-micDecayFactor) * (1 - distanceFactor));
                if (currentBrightness > brightnessMic) {
                    brightnessMic = currentBrightness;
                    huemodMic = -0.02 * octaveDistance;
                    satmodMic = 0.02 * octaveDistance;
                }
                brightnessZeroMic = false;
            }
        }*/
        // Choose the brighter source
        float finalBrightness = 0.0;
        float finalHueMod = 0.0;
        float finalSatMod = 0.0;
        if ((brightnessMidi == 0 && brightnessMic == 0) || (brightnessZeroMidi && brightnessZeroMic)) {
            return; // every note has decayed
        } else {
            if (brightnessMidi >= brightnessMic) {
                finalBrightness = brightnessMidi;
                finalHueMod = huemodMidi;
                finalSatMod = satmodMidi;
            } else {
                finalBrightness = brightnessMic;
                finalHueMod = huemodMic;
                finalSatMod = satmodMic;
            }
            CRGB color = CHSV(max(hueBase + finalHueMod, 0.0f) * 255, (satBase + finalSatMod) * 255, finalBrightness*2);
            writeLeds(color);
        }
        message_animation note;
        bool gotNote;
        if (overridden(1000 / FPS, &note, &gotNote)) return;
        if (gotNote) addMidiNote(note);
    }
}


void LedHandler::runBlinkOld() {
    float targetRgb[3] = {50, 0, 0};
    float currentRgb[3] = {0, 0, 0};
    int steps = 100; // Number of steps for fading
    int delayTime = 10; // Delay time in milliseconds for each step

    // Increase brightness
    for (int i = 0; i <= steps; i++) {
        currentRgb[0] = (targetRgb[0] / steps) * i;
        currentRgb[1] = (targetRgb[1] / steps) * i;
        currentRgb[2] = (targetRgb[2] / steps) * i;
        //ESP_LOGI("LED", "Brightness: %.2f, rgb: %d, %d, %d", (float)i, (int)currentRgb[0], (int)currentRgb[1], (int)currentRgb[2]);
        CRGB color = CRGB(currentRgb[0], currentRgb[1], currentRgb[2]);
        writeLeds(color);
        vTaskDelay(pdMS_TO_TICKS(delayTime));
    }

    // Decrease brightness
    for (int i = steps; i >= 0; i--) {
        currentRgb[0] = (targetRgb[0] / steps) * i;
        currentRgb[1] = (targetRgb[1] / steps) * i;
        currentRgb[2] = (targetRgb[2] / steps) * i;
        CRGB color = CRGB(currentRgb[0], currentRgb[1], currentRgb[2]);
        writeLeds(color);
        vTaskDelay(pdMS_TO_TICKS(delayTime));
    }
}


void LedHandler::runCandle() {
    message_animation animation = getAnimation();
    unsigned long long masterStartTime = animation.animationParams.candle.startTime;
    setMicrosUntilStart(masterStartTime);
    if (getMicrosUntilStart() > 0) {
        ledsOff();
        if (overridden(getMicrosUntilStart() / 1000)) return;
    }
    if (animation.animationParams.candle.duration == 0) {
        // Continuous candle: fade in once then flicker until something else arrives.
        float hue        = (float)animation.animationParams.candle.hue;
        float saturation = (float)animation.animationParams.candle.saturation;
        float value      = (float)animation.animationParams.candle.value;
        int   steps      = 24;
        int   fadeMs     = 1200;
        auto  randFloat  = []() { return (float)rand() / (float)RAND_MAX; };
        // Fade in
        for (int i = 0; i < steps; i++) {
            CRGB color = CHSV(hue, saturation, value * ((float)i / steps));
            writeLeds(color);
            if (overridden(fadeMs / steps)) return;
        }
        // Flicker forever — realistic candle parameters
        float lastFlicker = value;
        while (true) {
            float target  = value * (0.75f + 0.25f * randFloat());
            lastFlicker   = 0.88f * lastFlicker + 0.12f * target;
            // Occasional brief gust: drop to 60% for one frame
            if (randFloat() < 0.03f) lastFlicker = value * 0.60f;
            CRGB color = CHSV(hue + randFloat() * 6.0f, saturation, lastFlicker);
            writeLeds(color);
            if (overridden(30 + (int)(randFloat() * 60))) return;
        }
    }
    candleLight(
        animation.animationParams.candle.duration,
        animation.animationParams.candle.hue,
        animation.animationParams.candle.saturation,
        animation.animationParams.candle.value
    );
}


// What plays stops and what is queued is thrown away
void LedHandler::resetLedTask() {
    pauseAnimations();
    resumeAnimations();
}

// From any task but the ledTask. The running animation stops and the leds stay
// off, whatever arrives, until resumeAnimations().
void LedHandler::pauseAnimations() {
    pauseRequested = true;
    xQueueReset(ledQueue);
    message_animation wake = createAnimation(OFF);
    xQueueSend(ledQueue, &wake, 0); // ends whatever wait the ledTask is in
    for (int i = 0; i < 200 && !paused; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!paused) ESP_LOGW("LED", "ledTask did not pause within 2 s");
}

void LedHandler::resumeAnimations() {
    xQueueReset(ledQueue);
    pauseRequested = false;
    for (int i = 0; i < 10 && paused; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

// True when something else arrived and the caller should return too
bool LedHandler::candleLight(unsigned long long duration, float hue, float saturation, float value) {
    // Clamp hue and saturation for colorful candle effect
       // Ensure deeper, vivid color
    unsigned long long fadeTime = duration * 0.35;
    unsigned long long steadyTime = duration - 2 * fadeTime;
    int steps = 24; // Fewer steps for smoother fade
    // Helper for random float between 0 and 1
    auto randFloat = []() { return (float)rand() / (float)0x7fff; };
    // Even gentler flicker: amplitude extremely close to 1.0
    float flickerMin = 0.999995f;
    float flickerMax = 1.00001f;
    int flickerBaseDelay = 280; // ms, even slower flicker
    int flickerVarDelay = 4;    // ms, very consistent timing
    // Fade in
    for (int i = 0; i < steps; i++) {
        float fadeVal = value * ((float)i / steps);
        float flicker = fadeVal * (flickerMin + (flickerMax - flickerMin) * randFloat());
        CRGB color = CHSV(hue, saturation, flicker);
        writeLeds(color);
        if (overridden(fadeTime / steps)) return true;
    }
    // Steady flicker
    unsigned long long startSteady = millis();
    float lastFlicker = value;
    while (millis() - startSteady < steadyTime) {
        float targetFlicker = value * (flickerMin + (flickerMax - flickerMin) * randFloat());
        // Even heavier interpolation for extremely gentle flicker
        float flicker = 0.9998f * lastFlicker + 0.0002f * targetFlicker;
        lastFlicker = flicker;
        CRGB color = CHSV(hue, saturation, flicker);
        writeLeds(color);
        if (overridden(flickerBaseDelay + rand() % flickerVarDelay)) return true; // Even slower, more gentle interval
    }
    // Fade out
    for (int i = steps; i >= 0; i--) {
        float fadeVal = value * ((float)i / steps);
        float flicker = fadeVal * (flickerMin + (flickerMax - flickerMin) * randFloat());
        CRGB color = CHSV(hue, saturation, flicker);
        writeLeds(color);
        if (overridden(fadeTime / steps)) return true;
    }
    ledsOff();
    return false;
}

void LedHandler::runBreath() {
    message_animation anim = getAnimation();
    animation_breath& p = anim.animationParams.breath;

    // Wait until startTime
    unsigned long long microsUntil = calculateMicrosUntilStart(p.startTime);
    if (microsUntil > 0 && microsUntil < 30000000ULL) {
        if (overridden(microsUntil / 1000)) return;
    }

    // Phase offset based on distance from center
    float dist = getDistanceFromCenter();
    float maxDist = getMaxDistanceFromCenter();
    uint32_t phaseOffsetMs = (maxDist > 0.0f)
        ? (uint32_t)((dist / maxDist) * (float)p.spreadDelay)
        : 0;

    uint32_t cycleMs = p.cycleDuration > 0 ? p.cycleDuration : 4000;
    uint32_t count = 0;

    while (true) {
        if (p.repetitions > 0 && count >= p.repetitions) break;

        // Each cycle: sine fade in then out over cycleMs
        uint32_t stepMs = 20;
        uint32_t steps = cycleMs / stepMs;
        for (uint32_t i = 0; i < steps; i++) {
            // Apply phase offset by shifting the position in the cycle
            uint32_t effectiveMs = (i * stepMs + phaseOffsetMs) % cycleMs;
            float phase = (float)effectiveMs / (float)cycleMs; // 0.0 – 1.0
            float brightness = sinf(phase * M_PI) * (float)p.brightness;
            if (brightness < 0) brightness = 0;

            CRGB color = CHSV(p.hue, p.saturation, (uint8_t)brightness);
            writeLeds(color);
            if (overridden(stepMs)) return;
        }
        count++;
    }
}

// One window of a burning house. Catch, burn, gutter out, stay dark, catch
// again — forever, off a single broadcast. Every duration is drawn fresh each
// cycle, so a hundred windows never fall into step with each other.
void LedHandler::runHearth() {
    message_animation anim = getAnimation();
    animation_hearth p = anim.animationParams.hearth;

    const uint32_t frameMs = 40;
    auto randFloat = []() { return (float)(esp_random() & 0xFFFF) / 65535.0f; };
    auto randRange = [](uint16_t lo, uint16_t hi) -> uint32_t {
        return (hi > lo) ? lo + (esp_random() % (uint32_t)(hi - lo + 1)) : lo;
    };
    // Start somewhere random in the cycle. Without this every window in the
    // house lights and dies together for the first few minutes.
    if (overridden(randRange(0, p.maxBurnS + p.maxDarkS) * 250)) return;

    while (true) {
        // this flame's character: hue and peak drift per cycle so the same
        // window never looks like the same lamp twice
        int hueShift = (int)(esp_random() % (uint32_t)(p.hueVariance * 2 + 1)) - p.hueVariance;
        uint8_t hue = (uint8_t)(((int)p.hue + hueShift + 256) % 256);
        float peak = p.brightness * (0.75f + 0.25f * randFloat());

        uint32_t steps = p.fadeInMs / frameMs;
        if (steps < 1) steps = 1;
        for (uint32_t i = 0; i <= steps; i++) {
            float t = (float)i / (float)steps;
            writeLeds(CHSV(hue, p.saturation, (uint8_t)(peak * t * t)));  // ease in, like catching
            if (overridden(frameMs)) return;
        }

        // Smoothing this hard (the candle uses 0.88/0.12) leaves a swing of about
        // one level in 255 between gusts — invisible, so all you saw was the gust
        // dipping once a second and crawling back: slow pulsing, not a flame.
        // Follow the target much more closely, over a wider range, on an
        // irregular frame so it never falls into a rhythm.
        uint32_t burnMs = randRange(p.minBurnS, p.maxBurnS) * 1000;
        float flicker = peak;
        for (uint32_t t = 0; t < burnMs; ) {
            uint32_t step = 25 + (esp_random() % 45);
            float target = peak * (0.45f + 0.55f * randFloat());
            flicker = 0.55f * flicker + 0.45f * target;
            if ((esp_random() % 100) < p.flarePercent) flicker = peak * 0.35f;  // gust
            writeLeds(CHSV(hue + (uint8_t)(randFloat() * 8.0f), p.saturation, (uint8_t)flicker));
            if (overridden(step)) return;
            t += step;
        }

        // A flame flares before it dies. Without this the window just dims,
        // which reads as someone turning a knob rather than a candle going out.
        float flare = fminf(255.0f, peak * 1.3f);
        for (uint32_t i = 0; i < 5; i++) {
            writeLeds(CHSV(hue, p.saturation, (uint8_t)(peak + (flare - peak) * (i / 4.0f))));
            if (overridden(frameMs)) return;
        }
        uint32_t outSteps = p.fadeOutMs / frameMs;
        if (outSteps < 1) outSteps = 1;
        for (uint32_t i = 0; i <= outSteps; i++) {
            float t = 1.0f - (float)i / (float)outSteps;
            float v = flare * t * t * (0.8f + 0.2f * randFloat()); // still guttering on the way down
            writeLeds(CHSV(hue, p.saturation, (uint8_t)v));
            if (overridden(frameMs)) return;
        }

        ledsOff();
        if (overridden(randRange(p.minDarkS, p.maxDarkS) * 1000)) return;
    }
}

void LedHandler::runBioluminescence() {
    message_animation anim = getAnimation();
    animation_bioluminescence& p = anim.animationParams.bioluminescence;

    uint32_t count = 0;
    uint32_t stepMs = 16;

    // Random initial offset so lamps don't all start at the same time
    uint32_t initDelay = (esp_random() % (p.maxInterval > 0 ? p.maxInterval : 5000));
    if (overridden(initDelay)) return;

    while (true) {
        if (p.repetitions > 0 && count >= p.repetitions) break;

        // Random hue variation per pulse
        int32_t hueShift = (int32_t)(esp_random() % (p.hueVariance * 2 + 1)) - p.hueVariance;
        uint8_t pulseHue = (uint8_t)((p.hue + hueShift + 256) % 256);

        uint32_t halfFade = p.fadeDuration / 2;
        uint32_t fadeSteps = halfFade / stepMs;
        if (fadeSteps < 1) fadeSteps = 1;

        // Fade in
        for (uint32_t i = 0; i <= fadeSteps; i++) {
            float t = (float)i / (float)fadeSteps;
            uint8_t bri = (uint8_t)(t * t * p.brightness); // ease-in
            writeLeds(CHSV(pulseHue, p.saturation, bri));
            if (overridden(stepMs)) return;
        }

        // Fade out
        for (uint32_t i = fadeSteps; i > 0; i--) {
            float t = (float)i / (float)fadeSteps;
            uint8_t bri = (uint8_t)(t * t * p.brightness); // ease-out
            writeLeds(CHSV(pulseHue, p.saturation, bri));
            if (overridden(stepMs)) return;
        }
        ledsOff();

        // Random pause before next pulse
        uint32_t interval = p.minInterval + (esp_random() % (p.maxInterval - p.minInterval + 1));
        if (overridden(interval)) return;

        count++;
    }
}
