// =============================================
// Sparkles API — all endpoints as named exports
// =============================================

const BASE = '';

// ---- Device list ----
export const getAddressList = () =>
  fetch(`${BASE}/getAddressList`).then(r => r.json());

export const removeDevice = (index) =>
  fetch(`${BASE}/removeDevice?index=${index}`).then(r => r.json());

export const removeAllDevices = () =>
  fetch(`${BASE}/removeAllDevices`).then(r => r.json());

// ---- Global commands ----
export const commandSyncAll = () =>
  fetch(`${BASE}/commandSyncAll`).then(r => r.json());

// Parallel resync (batches of 5), much faster than Sync All for anything
// beyond a couple of boards — Sync All runs strictly one board at a time,
// 3 full passes, ~2s per board even when it's already responding.
export const commandSyncFast = () =>
  fetch(`${BASE}/commandSyncFast`).then(r => r.json());

export const commandBlinkAll = () =>
  fetch(`${BASE}/commandBlinkAll`).then(r => r.json());

export const commandBatteryBlinkAll = () =>
  fetch(`${BASE}/commandBatteryBlinkAll`).then(r => r.json());

export const commandStrobeAll = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/commandStrobeAll?${qs}`).then(r => r.json());
};

export const setLogLevel = (level) =>
  fetch(`${BASE}/commandSetLogLevel?level=${level}`).then(r => r.json());

export const commandAnimate = () =>
  fetch(`${BASE}/commandAnimate`).then(r => r.json());

export const commandAnimationOff = () =>
  fetch(`${BASE}/commandAnimationOff`).then(r => r.json());

// ---- Per-device commands ----
export const submitPositions = (boardId, xpos, ypos, zpos) =>
  fetch(`${BASE}/submitPositions?xpos=${xpos}&ypos=${ypos}&zpos=${zpos}&boardId=${boardId}`).then(r => r.json());

export const commandResetChirp = () =>
  fetch(`${BASE}/commandResetChirp`).then(r => r.json());

export const commandResetClient = (boardId) =>
  fetch(`${BASE}/commandResetClient?boardId=${boardId}`).then(r => r.json());

export const commandBlink = (boardId) =>
  fetch(`${BASE}/commandBlink?boardId=${boardId}`).then(r => r.json());

export const commandTimerTest = () =>
  fetch(`${BASE}/commandTimerTest`).then(r => r.json());

export const commandMessage = (boardId) =>
  fetch(`${BASE}/commandMessage?boardId=${boardId}`).then(r => r.json());

export const commandSync = (index) =>
  fetch(`${BASE}/commandSync?index=${index}`).then(r => r.json());

export const setMaintenanceMode = (active) =>
  fetch(`${BASE}/setMaintenanceMode?active=${active}`, { method: 'POST' }).then(r => r.json());

export const commandShimmer = (boardId = -1) =>
  fetch(`${BASE}/commandShimmer?boardId=${boardId}`).then(r => r.json());

export const commandHearth = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/commandHearth?${qs}`).then(r => r.json());
};

// the drift, the idle default
export const getDrift = () =>
  fetch(`${BASE}/getDrift`).then(r => r.json());

export const setDrift = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/setDrift?${qs}`).then(r => r.json());
};

export const commandDrift = () =>
  fetch(`${BASE}/commandDrift`).then(r => r.json());

export const commandBioluminescence = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/commandBioluminescence?${qs}`).then(r => r.json());
};

export const commandBreath = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/commandBreath?${qs}`).then(r => r.json());
};

export const commandCandleAll = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/commandCandleAll?${qs}`).then(r => r.json());
};

// ---- System info & settings ----
export const getSystemInfo = () =>
  fetch(`${BASE}/getSystemInfo`).then(r => r.json());

export const getAnimateStatus = () =>
  fetch(`${BASE}/getAnimateStatus`).then(r => r.json());

export const setTime = (year, month, day, hour, minute, second) =>
  fetch(`${BASE}/setTime?year=${year}&month=${month}&day=${day}&hours=${hour}&minutes=${minute}&seconds=${second}`).then(r => r.json());

export const setSleepTime = (hours, minutes, seconds) =>
  fetch(`${BASE}/setSleepTime?hours=${hours}&minutes=${minutes}&seconds=${seconds}`).then(r => r.json());

export const setWakeupTime = (hours, minutes, seconds) =>
  fetch(`${BASE}/setWakeupTime?hours=${hours}&minutes=${minutes}&seconds=${seconds}`).then(r => r.json());

export const sleepUntil = (hours, minutes, seconds = 0, skipResync = false) =>
  fetch(`${BASE}/sleepUntil?hours=${hours}&minutes=${minutes}&seconds=${seconds}&skipResync=${skipResync}`).then(r => r.json());

export const sleepUntilCancel = () =>
  fetch(`${BASE}/sleepUntilCancel`).then(r => r.json());

export const wakeCancel = () =>
  fetch(`${BASE}/wakeCancel`).then(r => r.json());

export const sleepNow = () =>
  fetch(`${BASE}/sleepNow`).then(r => r.json());

export const wakeNow = () =>
  fetch(`${BASE}/wakeNow`).then(r => r.json());

export const setManualSleepMode = (active) =>
  fetch(`${BASE}/setManualMode?active=${active}`).then(r => r.json());

export const toggleLogging = () =>
  fetch(`${BASE}/toggleLogging`).then(r => r.json());

export const toggleTestMode = (spacing = 1.0) =>
  fetch(`${BASE}/toggleTestMode?spacing=${spacing}`).then(r => r.json());

export const commandOTAUpdate = () =>
  fetch(`${BASE}/commandOTAUpdate`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(body.detail ?? 'OTA could not be started');
    return body;
  });

// which network and url an OTA would hand the clients right now
export const getOtaNetwork = () =>
  fetch(`${BASE}/otaNetwork`).then(r => r.json());

export const reannounce = () =>
  fetch(`${BASE}/reannounce`).then(r => r.json());

export const resetSystem = () =>
  fetch(`${BASE}/resetSystem`).then(r => r.json());

export const resetClients = () =>
  fetch(`${BASE}/resetClients`).then(r => r.json());

export const factoryReset = () =>
  fetch(`${BASE}/factoryReset`).then(r => r.json());

// ---- Animations ----
export const setSyncAsyncParams = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/setSyncAsyncParams?${qs}`).then(r => r.json());
};

// ---- MIDI ----
export const getMidiParams = () =>
  fetch(`${BASE}/getMidiParams`).then(r => r.json());

// a rejected parameter comes back from FastAPI with detail as a list, not a string
export const setMidiParams = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/setMidiParams?${qs}`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(typeof body.detail === 'string' ? body.detail : 'MIDI params were not saved');
    return body;
  });
};

// ---- Sleep test ----
export const runSleepTest = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/sleepTest?${qs}`).then(r => r.json());
};

export const cancelSleepTest = () =>
  fetch(`${BASE}/sleepTestCancel`).then(r => r.json());

export const getSleepTestReport = () =>
  fetch(`${BASE}/sleepTestReport`).then(r => r.json());

// ---- Lamp colors (persisted on the raspi, stamped into music messages) ----
export const getColors = () =>
  fetch(`${BASE}/colors`).then(r => r.json());

export const setColors = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/setColors?${qs}`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(typeof body.detail === 'string' ? body.detail : 'Colors were not saved');
    return body;
  });
};

// ---- Darkroom ----
export const getDarkroomParams = () =>
  fetch(`${BASE}/getDarkroomParams`).then(r => r.json());

export const setDarkroomParams = (params) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/setDarkroomParams?${qs}`).then(r => r.json());
};

// ---- Calibration ----
export const commandStartCalibration = () =>
  fetch(`${BASE}/commandStartCalibration`).then(r => r.json());

export const commandCancelCalibration = () =>
  fetch(`${BASE}/commandCancelCalibration`).then(r => r.json());

export const commandContinueCalibration = (x, y) =>
  fetch(`${BASE}/commandContinueCalibration?x=${x}&y=${y}`).then(r => r.json());

export const commandResetCalibration = () =>
  fetch(`${BASE}/commandResetCalibration`).then(r => r.json());

export const commandEndCalibration = () =>
  fetch(`${BASE}/commandEndCalibration`).then(r => r.json());

// one chirp, nothing measured or recorded — for hearing what it sounds like
export const commandTestChirp = () =>
  fetch(`${BASE}/commandTestChirp`).then(r => r.json());

export const commandChirpAtPosition = (x, y) =>
  fetch(`${BASE}/commandChirpAtPosition?x=${x}&y=${y}`).then(r => r.json());

export const getMapMeasurements = () =>
  fetch(`${BASE}/mapMeasurements`).then(r => r.json());

export const solveMap = (push = false, flip = false) =>
  fetch(`${BASE}/solveMap?push=${push}&flip=${flip}`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(body.detail ?? 'Solve failed');
    return body;
  });

export const clearMap = () =>
  fetch(`${BASE}/clearMap`).then(r => r.json());

export const commandStartDistanceCalibration = () =>
  fetch(`${BASE}/commandStartDistanceCalibration`).then(r => r.json());

export const commandContinueDistanceCalibration = () =>
  fetch(`${BASE}/commandContinueDistanceCalibration`).then(r => r.json());

export const commandAbortDistanceCalibration = () =>
  fetch(`${BASE}/commandAbortDistanceCalibration`).then(r => r.json());

// every board's result from the last distance calibration
export const getDistanceResults = () =>
  fetch(`${BASE}/distanceResults`).then(r => r.json());

// only these boards, the chirp device where it stood; the rest keep theirs
export const recalibrateDistances = (ids) =>
  fetch(`${BASE}/commandRecalibrateDistances?ids=${ids.join(',')}`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(body.detail ?? 'Not started');
    return body;
  });

export const acceptDistance = (boardId, accepted = true) =>
  fetch(`${BASE}/distanceAccept?boardId=${boardId}&accepted=${accepted}`).then(r => r.json());

export const setDistance = (boardId, distance) =>
  fetch(`${BASE}/setDistance?boardId=${boardId}&distance=${distance}`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(typeof body.detail === 'string' ? body.detail : 'Distance 0–500 m');
    return body;
  });

export const distanceView = (params) =>
  fetch(`${BASE}/distanceView?${new URLSearchParams(params)}`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(typeof body.detail === 'string' ? body.detail : 'Not shown');
    return body;
  });

export const distanceWave = (speed, duration) =>
  fetch(`${BASE}/commandDistanceWave?speed=${speed}&duration=${duration}`).then(async r => {
    const body = await r.json();
    // a 422 carries a list: a value out of range
    if (!r.ok) throw new Error(typeof body.detail === 'string' ? body.detail : 'Speed 0.1–20 m/s, flash 20–2000 ms');
    return body;
  });

export const commandTestCalibration = () =>
  fetch(`${BASE}/commandTestCalibration`).then(r => r.json());

// ---- Speaker latency test ----
// burst after burst with one board at a known distance, streamed per burst
export const latencyTest = ({ boardId, distance, bursts = 60, gap = 0, label = '' }) =>
  new EventSource(`${BASE}/latencyTest?${new URLSearchParams({ boardId, distance, bursts, gap, label })}`);

// ends after the burst in flight, from any browser; the run is kept
export const stopLatencyTest = () =>
  fetch(`${BASE}/latencyTestStop`).then(r => r.json());

export const getLatencyStatus = () =>
  fetch(`${BASE}/latencyStatus`).then(r => r.json());

export const getLatencyRuns = () =>
  fetch(`${BASE}/latencyRuns`).then(r => r.json());

export const clearLatencyRuns = () =>
  fetch(`${BASE}/latencyRunsClear`).then(r => r.json());

// what distance calibrations take off every chirp's flight time
export const getSpeakerDelay = () =>
  fetch(`${BASE}/speakerDelay`).then(r => r.json());

export const setSpeakerDelay = (ms) =>
  fetch(`${BASE}/setSpeakerDelay?${new URLSearchParams({ ms })}`).then(r => r.json());

// the air temperature, and the speed of sound the master works distances out with
export const getAirTemp = () =>
  fetch(`${BASE}/airTemp`).then(r => r.json());

export const setAirTemp = (c) =>
  fetch(`${BASE}/setAirTemp?${new URLSearchParams({ c })}`).then(r => r.json());


export const getAudioLevel = () =>
  fetch(`${BASE}/audioLevel`).then(r => r.json());

export const setRmsThresholds = (rmsMin, rmsMax) =>
  fetch(`${BASE}/setRmsThresholds?rmsMin=${rmsMin}&rmsMax=${rmsMax}`).then(async r => {
    const body = await r.json();
    if (!r.ok) throw new Error(body.detail ?? 'Could not store thresholds');
    return body;
  });

export const getAppSettings = () =>
  fetch(`${BASE}/appSettings`).then(r => r.json());

export const setAppSettings = (body) =>
  fetch(`${BASE}/appSettings`, { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) }).then(r => r.json());

export const commandTestSleepCycle = (sleepDurationS = 15, phaseDurationS = 60) =>
  new EventSource(`/commandTestSleepCycle?sleep_duration_s=${sleepDurationS}&phase_duration_s=${phaseDurationS}`);

// ---- System health ----
// One board at a time, three passes, streamed as it goes — the tally only
// means something if the boards that stayed quiet are named.
export const systemHealthCheck = ({ replyTimeout = 1.0, passes = 3 } = {}) =>
  new EventSource(`${BASE}/systemHealth?replyTimeout=${replyTimeout}&passes=${passes}`);

export const commandHealthPing = (boardId = -1) =>
  fetch(`${BASE}/commandHealthPing?boardId=${boardId}`).then(r => r.json());

// ---- Muse headband (test rig) ----
// settling score → brightness on every lamp, no positions involved
export const brainStart = (params = {}) => {
  const qs = new URLSearchParams(params).toString();
  return fetch(`${BASE}/brain/start${qs ? '?' + qs : ''}`, { method: 'POST' }).then(r => r.json());
};

export const brainStop = () =>
  fetch(`${BASE}/brain/stop`, { method: 'POST' }).then(r => r.json());

// learn the visitor's baseline again, keeping the headband connected
export const brainReset = () =>
  fetch(`${BASE}/brain/reset`, { method: 'POST' }).then(r => r.json());

// change the lamp curve under a running session: start, up and/or down
export const brainTune = (params = {}) =>
  fetch(`${BASE}/brain/tune?${new URLSearchParams(params)}`, { method: 'POST' }).then(r => r.json());

// guided tests: meditation, desk or talk, recorded raw on the pi
export const brainRecord = (label, seconds) =>
  fetch(`${BASE}/brain/record?${new URLSearchParams({ label, seconds })}`, { method: 'POST' }).then(r => r.json());

export const brainRecordStop = () =>
  fetch(`${BASE}/brain/record/stop`, { method: 'POST' }).then(r => r.json());

export const getBrainRecordings = () =>
  fetch(`${BASE}/brain/recordings`).then(r => r.json());

export const brainRecordingUrl = (name) => `${BASE}/brain/recordings/${encodeURIComponent(name)}`;

// every headband session, logged on the pi
export const getBrainSessions = () =>
  fetch(`${BASE}/brain/sessions`).then(r => r.json());

export const brainSessionUrl = (name) => `${BASE}/brain/sessions/${encodeURIComponent(name)}`;

// how much each signal counts toward the lamps, and named sets of those
const jsonPost = (url, body, method = 'POST') =>
  fetch(url, { method, headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) })
    .then(r => r.json());

export const brainWeights = (weights) => jsonPost(`${BASE}/brain/weights`, weights);

export const getBrainPresets = () =>
  fetch(`${BASE}/brain/presets`).then(r => r.json());

export const brainPresetSave = (name, weights) => jsonPost(`${BASE}/brain/presets`, { name, weights });

export const brainPresetDelete = (name) =>
  fetch(`${BASE}/brain/presets/${encodeURIComponent(name)}`, { method: 'DELETE' }).then(r => r.json());

export const getBrainStatus = () =>
  fetch(`${BASE}/brain/status`).then(r => r.json());

// is the headband on and in range? skipped while a session holds the link
export const getBrainDevices = () =>
  fetch(`${BASE}/brain/devices`).then(r => r.json());
