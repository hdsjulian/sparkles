"""
serial_bridge.py – direct serial connection to the master ESP32.

Runs a background reader thread that parses newline-delimited JSON frames
and fans them out to registered async queues.
Pi → ESP32: call send(dict) to queue a command frame.

The master port is SPARKLES_MASTER_PORT if set, otherwise the single device
matching SPARKLES_PORT_GLOB (the Espressif by-id path).

Optionally forwards selected events to a T-Beam running Meshtastic via
its SerialModule (SPARKLES_TBEAM_PORT env var, e.g. /dev/ttyUSB0).
If the port is absent or fails to open, forwarding is silently skipped.
"""

import asyncio
import collections
import glob
import json
import logging
import math
import os
import queue
import socket
import subprocess
import threading
import time
from collections import defaultdict

import serial

logger = logging.getLogger("serial_bridge")

_MASTER_PORT = os.environ.get("SPARKLES_MASTER_PORT")
# single ESP32, so we just grab the one Espressif serial device by its stable by-id path
_PORT_GLOB = os.environ.get("SPARKLES_PORT_GLOB",
                            "/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_*")
_DEFAULT_PORT = "/dev/ttyACM0"
_BAUD = 115200
# music clients (aubioAlgo, keyboard_midi) inject their commands here; the bridge
# owns the single master serial port, so it forwards them onto the write queue
_MUSIC_SOCK = os.environ.get("SPARKLES_MUSIC_SOCK", "/tmp/music.sock")
# a music gap longer than this means piano/mic activity is resuming after idle
_IDLE_RESUME_SECONDS = int(os.environ.get("SPARKLES_IDLE_RESUME", "300"))
# The two networks this pi is ever on — its own AP when WLIAN is out of range,
# see setup/06_wifi.sh, which is what creates both profiles. A client leaving
# ESP-NOW for an OTA has no way to know either one, so we hand them over.
_OTA_NETWORKS = {
    "WLIAN":    os.environ.get("SPARKLES_WLIAN_PSK", "WaldMoeveBowieCanyon"),
    "Sparkles": os.environ.get("SPARKLES_AP_PSK", "SparklesAdmin"),
}

_TBEAM_PORT = os.environ.get("SPARKLES_TBEAM_PORT", "")
_TBEAM_BAUD = int(os.environ.get("SPARKLES_TBEAM_BAUD", "38400"))

_BATTERY_CRITICAL = int(os.environ.get("SPARKLES_BATTERY_CRITICAL", "15"))
_HEALTH_INTERVAL  = int(os.environ.get("SPARKLES_HEALTH_INTERVAL", "300"))  # seconds
_LOG_BUFFER_SIZE  = 2000
_SERIAL_LOG_PATH  = os.environ.get("SPARKLES_SERIAL_LOG", "/home/julian/sparkles/serial.log")
# persisted lamp colors, stamped into every music message (hue 0-360, saturation 0-255)
_COLORS_PATH      = os.environ.get("SPARKLES_COLORS", "/home/julian/sparkles/sparkles-api/colors.json")
# shimmer palette -1: its own hue and saturation, else one of SHIMMER_PALETTES
_DEFAULT_COLORS   = {"midi": {"hue": 25, "saturation": 200},
                     "shimmer": {"hue": 31, "saturation": 255, "palette": -1}}
# The drift's palettes, which the mic shimmer can take too: FastLED hue and
# saturation, dim end first. The same list, in the same order, is in
# LedHandler.cpp and the web ui's palettes.js; a change goes in all three, new
# ones at the end so saved choices keep their numbers.
SHIMMER_PALETTES = (
    ((21, 255), (14, 128), (7, 0)),         # ember: the shimmer's own, red to white
    ((200, 220), (240, 170), (20, 90)),     # dusk: violet, rose, peach
    ((160, 255), (172, 150), (150, 35)),    # moonlight: deep blue to cool white
    ((128, 255), (112, 170), (96, 60)),     # sea glass: aqua to pale mint
    ((96, 255), (130, 230), (190, 210)),    # aurora: green, teal, violet
    ((176, 255), (208, 200), (240, 140)),   # twilight: deep blue, violet, pink
    ((0, 255), (224, 40), (150, 170)),      # fire and ice: red, pale rose, icy blue
    ((32, 255), (56, 240), (76, 190)),      # firefly: warm gold to pale lime
    ((96, 255), (128, 200), (160, 60)),     # moonlit forest: leaf green to moonlight
    ((0, 255), (18, 255), (36, 210)),       # campfire: deep red, orange, gold, no white
)


def palette_colour(stops, along: float) -> tuple[int, int]:
    """(hue, saturation) at `along`, 0..1, the way the lamps work it out for the
    drift: straight between the stops, the short way round the hue wheel."""
    x = max(0.0, min(1.0, along)) * 2.0
    i = 1 if x >= 1.0 else 0
    t = x - i
    dh = stops[i + 1][0] - stops[i][0]
    if dh > 128:
        dh -= 256
    elif dh < -128:
        dh += 256
    hue = (stops[i][0] + round(dh * t)) % 256
    sat = round(stops[i][1] + (stops[i + 1][1] - stops[i][1]) * t)
    return hue, sat
# persisted sleep/wakeup schedule, re-pushed on every serial connect (master RAM loses it on reboot)
_SCHEDULE_PATH    = os.environ.get("SPARKLES_SCHEDULE", "/home/julian/sparkles/sparkles-api/schedule.json")
# persisted sleep-test event log — a long test (hours) must survive a page reload,
# a closed browser, or even a sparkles service restart; the UI replays this list
# through the same reducers it uses for live SSE, so history and live view agree
_SLEEP_TEST_EVENTS_PATH = os.environ.get("SPARKLES_SLEEP_TEST_EVENTS",
                                          "/home/julian/sparkles/sparkles-api/sleep_test_events.json")
# marker that a human set the clock via browser during this pi boot — only then is
# the pi's clock worth pushing (no internet, no rtc: a fresh boot has a stale clock)
_CLOCK_TRUST_PATH = os.environ.get("SPARKLES_CLOCK_TRUST", "/home/julian/sparkles/sparkles-api/clock_trust.json")
# the speaker's own delay, measured with a latency test and subtracted by the master
# from every calibration chirp; re-pushed on every serial connect like the schedule
_SPEAKER_PATH     = os.environ.get("SPARKLES_SPEAKER", "/home/julian/sparkles/sparkles-api/speaker.json")
# the air temperature, for the speed of sound the master turns flight times into
# distances with; re-pushed on every serial connect like the speaker delay
_AIR_PATH         = os.environ.get("SPARKLES_AIR", "/home/julian/sparkles/sparkles-api/air.json")
# the midi params (aubio thresholds, distance effects): the master holds them in RAM
# only, so they are re-pushed on every serial connect like the speaker delay
_MIDI_PARAMS_PATH = os.environ.get("SPARKLES_MIDI_PARAMS", "/home/julian/sparkles/sparkles-api/midi_params.json")
# the drift, the idle default: brightness range, glow and rest, palette. The
# master keeps them in its prefs too, this is pushed on connect so the two agree
_DRIFT_PATH = os.environ.get("SPARKLES_DRIFT", "/home/julian/sparkles/sparkles-api/drift.json")
DRIFT_DEFAULTS = {"min": 20, "max": 110, "glowS": 60, "restS": 30, "palette": 0,
                  "speed": 5, "turnMinS": 4, "turnMaxS": 12}
# The headband switched on with nobody wearing it: muse_bridge's slow pulse is
# coloured this blue, FastLED hue and saturation, which it never shows on a head.
# Singing or the keyboard have the lamps before it, for WAITING_YIELD s after
# their last frame; the website's animations until a Stop or the headband is
# next worn, the timed ones for long enough to play out.
WAITING_COLOR = (160, 210)
WAITING_YIELD = 3.0
WAITING_LASTING = {"breath", "hearth", "bioluminescence", "candle_all", "set_darkroom_params",
                   "drift", "animate_toggle"}
WAITING_TIMED = {"blink", "blink_all", "blink_battery_all", "strobe_all"}
WAITING_TIMED_S = 15.0


def sound_speed(temp_c: float) -> float:
    """Speed of sound in dry air, m/s: 343.2 at 20 °C, 337.3 at 10 °C."""
    return 331.3 * math.sqrt(1.0 + temp_c / 273.15)


class HealthMonitor:
    """Tracks device state and decides what to forward to the T-Beam."""

    def __init__(self, send_fn):
        self._send = send_fn          # callable(dict) — writes to T-Beam
        self._lock = threading.Lock()
        self._clients: dict[int, dict] = {}   # id → {bat, status}
        self._animating = False
        self._num_devices = 0
        self._start_time = __import__("time").monotonic()
        self._last_health = 0.0
        self._alerted_bat: set[int] = set()   # ids already alerted for low battery

    def ingest(self, frame: dict):
        import time
        event = frame.get("event", "")
        now = time.monotonic()

        with self._lock:
            if event == "update_board":
                cid = frame.get("id")
                if cid is None:
                    return
                prev = self._clients.get(cid, {})
                self._clients[cid] = {
                    "bat":    frame.get("batteryPercentage", prev.get("bat", 100)),
                    "status": frame.get("status", prev.get("status", "inactive")),
                }
                # alert: client lost
                if prev.get("status") == "active" and frame.get("status") == "inactive":
                    self._send({"t": "alert", "event": "client_lost",
                                "id": cid, "bat": self._clients[cid]["bat"]})
                # alert: client recovered
                if prev.get("status") == "inactive" and frame.get("status") == "active":
                    self._send({"t": "alert", "event": "client_back", "id": cid})
                # alert: battery critical (once per session)
                bat = self._clients[cid]["bat"]
                if bat <= _BATTERY_CRITICAL and cid not in self._alerted_bat:
                    self._alerted_bat.add(cid)
                    self._send({"t": "alert", "event": "bat_critical",
                                "id": cid, "bat": bat})

            elif event == "animate_status":
                self._animating = frame.get("status") is True or frame.get("status") == "true"

            elif event in ("num_devices", "status"):
                if event == "status":
                    self._animating = frame.get("animating") is True
                prev_n = self._num_devices
                self._num_devices = frame.get("numDevices", frame.get("boards", 0))
                # alert: master rebooted (devices dropped to 0)
                if prev_n > 0 and self._num_devices == 0:
                    self._send({"t": "alert", "event": "master_reboot"})

            # periodic health summary
            if now - self._last_health >= _HEALTH_INTERVAL:
                self._last_health = now
                self._send_health(now)

    def _send_health(self, now: float):
        active = [c for c in self._clients.values() if c["status"] == "active"]
        bats = [c["bat"] for c in active] or [0]
        self._send({
            "t":        "health",
            "active":   len(active),
            "total":    len(self._clients),
            "minBat":   min(bats),
            "avgBat":   round(sum(bats) / len(bats)),
            "animating": self._animating,
            "uptime":   int(now - self._start_time),
        })


class SerialBridge:
    # the waiting glow: when it last got through, when music was last heard,
    # and until when the website's animations hold it back
    waiting_at = 0.0
    waiting_held_until = 0.0
    _music_at = 0.0

    def __init__(self, port: str = _DEFAULT_PORT, baud: int = _BAUD):
        self._port = port
        self._baud = baud
        self._serial: serial.Serial | None = None
        # on-disk serial log (RX + management TX; music TX bypasses via send_line)
        try:
            os.makedirs(os.path.dirname(_SERIAL_LOG_PATH), exist_ok=True)
            self._log_file = open(_SERIAL_LOG_PATH, "a", buffering=1)
        except Exception as exc:
            logger.warning("Could not open serial log %s: %s", _SERIAL_LOG_PATH, exc)
            self._log_file = None
        self._thread: threading.Thread | None = None
        self._running = False
        # asyncio queues subscribed to all incoming events
        self._subscribers: list[asyncio.Queue] = []
        self._subscribers_lock = threading.Lock()
        # event listeners keyed by event name (for request/response pairing)
        self._event_listeners: dict[str, list[asyncio.Future]] = defaultdict(list)
        self._loop: asyncio.AbstractEventLoop | None = None
        # optional T-Beam forwarder
        self._tbeam: serial.Serial | None = self._open_tbeam()
        self._health = HealthMonitor(self._forward_to_tbeam) if self._tbeam else None
        # serial log buffer + subscribers
        self._log_buffer: collections.deque[str] = collections.deque(maxlen=_LOG_BUFFER_SIZE)
        self._log_subscribers: list[asyncio.Queue] = []
        # watchdog: timestamps for stale detection
        self._last_frame_time: float = 0.0
        self._connected_since: float = 0.0  # when port was last opened successfully
        self._last_music_time: float = 0.0  # for the installation_active resume edge
        # set by main.py while the Muse headband is on a head: the lamps are its
        # then, so pitch detection and the keyboard are dropped
        self.music_paused: bool = False
        # set to True to keep reader thread from reconnecting (e.g. during firmware flash)
        self._pause_reconnect: bool = False
        # outbound write queue — serial writes happen on the reader thread, never the event loop.
        # sized for the 30 Hz music stream plus keyboard bursts now sharing this queue
        self._send_queue: queue.Queue = queue.Queue(maxsize=256)
        # lamp colors and sleep schedule, raspi is the source of truth (persisted across reboots)
        self.colors = self._load_colors()
        self.schedule = self._load_schedule()
        self.speaker = self._load_speaker()
        self.air = self._load_air()
        self.midi_params = self._load_midi_params()
        self.drift = self._load_drift()
        self.clock_trusted = self._load_clock_trust()
        self._clock_negotiated = True  # armed (set False) on each serial connect
        self.sleep_test_events = self._load_sleep_test_events()

    # ------------------------------------------------------------------
    # T-Beam forwarder
    # ------------------------------------------------------------------

    @staticmethod
    def _open_tbeam() -> "serial.Serial | None":
        if not _TBEAM_PORT:
            return None
        try:
            s = serial.Serial(_TBEAM_PORT, _TBEAM_BAUD, timeout=1)
            logger.info("T-Beam forwarder opened on %s @ %d", _TBEAM_PORT, _TBEAM_BAUD)
            return s
        except Exception as exc:
            logger.warning("T-Beam not available on %s: %s", _TBEAM_PORT, exc)
            return None

    def _forward_to_tbeam(self, frame: dict):
        if self._tbeam is None or not self._tbeam.is_open:
            return
        try:
            self._tbeam.write((json.dumps(frame) + "\n").encode())
        except Exception as exc:
            logger.warning("T-Beam write failed: %s", exc)
            self._tbeam = None  # stop trying until restart

    # ------------------------------------------------------------------
    # Lifecycle
    # ------------------------------------------------------------------

    def start(self, loop: asyncio.AbstractEventLoop):
        self._loop = loop
        self._running = True
        self._thread = threading.Thread(target=self._reader, daemon=True, name="serial-reader")
        self._thread.start()
        threading.Thread(target=self._writer, daemon=True, name="serial-writer").start()
        threading.Thread(target=self._music_socket_server, daemon=True, name="music-socket").start()
        logger.info("Serial bridge started, will connect to %s @ %d", self._port, self._baud)

    def stop(self):
        self._running = False
        if self._serial and self._serial.is_open:
            self._serial.close()
        if self._tbeam and self._tbeam.is_open:
            self._tbeam.close()
        logger.info("Serial bridge stopped")

    def release_port(self):
        """Close the serial port and pause reconnection so esptool can claim it."""
        self._pause_reconnect = True
        if self._serial and self._serial.is_open:
            self._serial.close()
        logger.info("Serial port released for external use")

    def resume_port(self):
        """Allow the reader thread to reconnect after external tool is done."""
        self._pause_reconnect = False
        logger.info("Serial port reconnect resumed")

    def _emit_serial_status(self, connected: bool):
        self._dispatch({"event": "serial_status", "connected": connected})

    # ------------------------------------------------------------------
    # Music socket — aubio/keyboard inject music commands here, we own the port
    # ------------------------------------------------------------------

    def _handle_music_client(self, conn: socket.socket):
        buf = b""
        source = None       # only muse_bridge names itself, with a hello line
        try:
            while self._running:
                data = conn.recv(4096)
                if not data:
                    break
                buf += data
                while b"\n" in buf:
                    raw, buf = buf.split(b"\n", 1)
                    line = raw.strip().decode("utf-8", errors="ignore")
                    if not line:
                        continue
                    if line.startswith('{"hello"'):
                        try:
                            source = json.loads(line).get("hello")
                        except ValueError:
                            pass
                        continue
                    # dropped rather than queued, so taking the headband off
                    # does not replay a backlog of notes
                    if self.music_paused and source != "muse":
                        continue
                    if source != "muse":
                        self._music_at = time.monotonic()
                    line = self._stamp_music_colors(line, source)
                    if line:
                        self.send_line(line)
        except Exception:
            pass
        finally:
            conn.close()

    # ------------------------------------------------------------------
    # Lamp colors — persisted here so master reboots can't lose them
    # ------------------------------------------------------------------

    @staticmethod
    def _load_colors() -> dict:
        try:
            with open(_COLORS_PATH) as f:
                stored = json.load(f)
            return {k: {**_DEFAULT_COLORS[k], **stored.get(k, {})} for k in _DEFAULT_COLORS}
        except Exception:
            return json.loads(json.dumps(_DEFAULT_COLORS))

    def set_colors(self, midi: dict | None = None, shimmer: dict | None = None):
        if midi:
            self.colors["midi"].update(midi)
        if shimmer:
            self.colors["shimmer"].update(shimmer)
        try:
            with open(_COLORS_PATH, "w") as f:
                json.dump(self.colors, f, indent=2)
        except Exception as exc:
            logger.warning("Could not save colors to %s: %s", _COLORS_PATH, exc)

    @staticmethod
    def _load_schedule() -> dict:
        try:
            with open(_SCHEDULE_PATH) as f:
                return json.load(f)
        except Exception:
            return {}

    def set_schedule(self, sleep: dict | None = None, wakeup: dict | None = None):
        if sleep is not None:
            self.schedule["sleep"] = sleep
        if wakeup is not None:
            self.schedule["wakeup"] = wakeup
        try:
            with open(_SCHEDULE_PATH, "w") as f:
                json.dump(self.schedule, f, indent=2)
        except Exception as exc:
            logger.warning("Could not save schedule to %s: %s", _SCHEDULE_PATH, exc)

    @staticmethod
    def _load_speaker() -> dict:
        try:
            with open(_SPEAKER_PATH) as f:
                return {"delayMs": float(json.load(f).get("delayMs", 0.0))}
        except Exception:
            return {"delayMs": 0.0}

    def set_speaker_delay(self, delay_ms: float):
        self.speaker = {"delayMs": round(float(delay_ms), 3)}
        try:
            with open(_SPEAKER_PATH, "w") as f:
                json.dump(self.speaker, f, indent=2)
        except Exception as exc:
            logger.warning("Could not save speaker delay to %s: %s", _SPEAKER_PATH, exc)
        self._send_speaker_delay()

    def _send_speaker_delay(self):
        self.send({"cmd": "set_speaker_delay", "us": int(round(self.speaker["delayMs"] * 1000))})

    @staticmethod
    def _load_air() -> dict:
        try:
            with open(_AIR_PATH) as f:
                return {"tempC": float(json.load(f).get("tempC", 20.0))}
        except Exception:
            return {"tempC": 20.0}

    def sound_speed(self) -> float:
        return sound_speed(self.air["tempC"])

    def set_air_temp(self, temp_c: float):
        self.air = {"tempC": round(float(temp_c), 1)}
        try:
            with open(_AIR_PATH, "w") as f:
                json.dump(self.air, f, indent=2)
        except Exception as exc:
            logger.warning("Could not save air temperature to %s: %s", _AIR_PATH, exc)
        self._send_sound_speed()

    def _send_sound_speed(self):
        self.send({"cmd": "set_sound_speed", "mps": round(self.sound_speed(), 2)})

    @staticmethod
    def _load_midi_params() -> dict:
        try:
            with open(_MIDI_PARAMS_PATH) as f:
                return json.load(f)
        except Exception:
            return {}

    def set_midi_params(self, params: dict):
        """params are the set_midi_params fields, without the cmd."""
        self.midi_params = dict(params)
        try:
            with open(_MIDI_PARAMS_PATH, "w") as f:
                json.dump(self.midi_params, f, indent=2)
        except Exception as exc:
            logger.warning("Could not save midi params to %s: %s", _MIDI_PARAMS_PATH, exc)
        self._send_midi_params()

    def _send_midi_params(self):
        # nothing saved yet: the master keeps its compiled-in defaults
        if self.midi_params:
            self.send({"cmd": "set_midi_params", **self.midi_params})

    @staticmethod
    def _load_drift() -> dict:
        try:
            with open(_DRIFT_PATH) as f:
                return {**DRIFT_DEFAULTS, **json.load(f)}
        except Exception:
            return dict(DRIFT_DEFAULTS)

    def set_drift(self, params: dict):
        self.drift = {**self.drift, **params}
        try:
            with open(_DRIFT_PATH, "w") as f:
                json.dump(self.drift, f, indent=2)
        except Exception as exc:
            logger.warning("Could not save drift to %s: %s", _DRIFT_PATH, exc)
        self._send_drift()

    def _send_drift(self):
        self.send({"cmd": "set_drift", **self.drift})

    @staticmethod
    def _load_sleep_test_events() -> list:
        try:
            with open(_SLEEP_TEST_EVENTS_PATH) as f:
                return json.load(f)
        except Exception:
            return []

    def _save_sleep_test_events(self):
        try:
            with open(_SLEEP_TEST_EVENTS_PATH, "w") as f:
                json.dump(self.sleep_test_events, f)
        except Exception as exc:
            logger.warning("Could not save sleep test events to %s: %s", _SLEEP_TEST_EVENTS_PATH, exc)

    def _record_sleep_test_event(self, event_name: str, frame: dict):
        # a fresh run supersedes whatever the last one left behind
        if event_name == "sleep_test_start":
            self.sleep_test_events = []
        self.sleep_test_events.append({"event": event_name, "data": frame, "ts": time.time()})
        self._save_sleep_test_events()

    @staticmethod
    def _boot_id() -> str:
        try:
            with open("/proc/sys/kernel/random/boot_id") as f:
                return f.read().strip()
        except Exception:
            return ""

    def _load_clock_trust(self) -> bool:
        try:
            with open(_CLOCK_TRUST_PATH) as f:
                saved = json.load(f)
            boot = self._boot_id()
            return bool(boot) and saved.get("boot_id") == boot
        except Exception:
            return False

    def mark_clock_trusted(self):
        self.clock_trusted = True
        self._clock_negotiated = True  # human sync outranks any pending negotiation
        try:
            with open(_CLOCK_TRUST_PATH, "w") as f:
                json.dump({"boot_id": self._boot_id(), "synced_at": time.time()}, f)
        except Exception as exc:
            logger.warning("Could not save clock trust marker: %s", exc)

    def _push_pi_clock(self):
        now = time.localtime()
        self.send({"cmd": "set_time", "year": now.tm_year, "month": now.tm_mon, "day": now.tm_mday,
                   "hours": now.tm_hour, "minutes": now.tm_min, "seconds": now.tm_sec})

    def _send_clock_and_schedule(self):
        """The master keeps clock and sleep schedule in RAM + NVS — re-push on every
        connect so a mid-night reboot rejoins the sleep phase. Clock rules:
        human-synced pi clock wins; otherwise negotiate — whoever has a clock
        donates it to the side that lost theirs (see _negotiate_clock)."""
        if self.clock_trusted:
            self._push_pi_clock()
        else:
            # ask what time the master thinks it is, negotiation continues in _dispatch
            self._clock_negotiated = False
            self.send({"cmd": "get_system_info"})
        if self.schedule.get("sleep"):
            self.send({"cmd": "set_sleep_time", **self.schedule["sleep"]})
        if self.schedule.get("wakeup"):
            self.send({"cmd": "set_wakeup_time", **self.schedule["wakeup"]})

    def _negotiate_clock(self, frame: dict):
        """Neither clock is human-synced: master survived a pi reboot -> adopt its
        clock; master lost its clock entirely -> our stale clock still beats 1970."""
        epoch = int(frame.get("epoch") or 0)
        if epoch > 1_700_000_000:
            # master epoch is wall time pretending to be utc, keep that convention
            wall = time.strftime("%Y-%m-%d %H:%M:%S", time.gmtime(epoch))
            try:
                subprocess.run(["sudo", "date", "-s", wall], check=True, timeout=5, capture_output=True)
                subprocess.run(["sudo", "fake-hwclock", "save"], timeout=5, capture_output=True)
                logger.info("Adopted master clock: %s", wall)
            except Exception as exc:
                logger.warning("Could not adopt master clock: %s", exc)
        else:
            logger.info("Master clock unset — pushing pi clock (not human-synced, better than nothing)")
            self._push_pi_clock()

    def _stamp_music_colors(self, line: str, source: str | None = None) -> str:
        """Inject the configured hue/saturation so clients always render the current color.
        None for a waiting glow that music or an animation has the lamps over."""
        try:
            msg = json.loads(line)
            cmd = msg.get("cmd")
            if cmd == "aubio_shimmer" and source == "muse" and msg.pop("waiting", False):
                # switched on, nobody wearing it: blue, behind music and animations
                now = time.monotonic()
                if now - self._music_at < WAITING_YIELD or now < self.waiting_held_until:
                    return None
                self.waiting_at = now
                msg["hue"], msg["saturation"] = WAITING_COLOR
                msg["muse"] = 2     # the master hands back the moment these stop
            elif cmd == "aubio_shimmer" and source == "muse":
                # the headband's calm: the shimmer colour at the calm point,
                # redder as the lamps sink below it, whiter as they rise above
                c = self.colors["shimmer"]
                tone = max(-1.0, min(1.0, float(msg.pop("tone", 0.0) or 0.0)))
                base = int(c["hue"]) * 255 // 360
                msg["hue"] = int(round(base * (1.0 + min(tone, 0.0))))
                msg["saturation"] = int(round(int(c["saturation"]) * (1.0 - max(tone, 0.0))))
                msg["muse"] = 1
            elif cmd == "aubio_shimmer":
                # config is the base color, aubio's pitch position (scale 0..1) rides
                # on top: higher pitch pulls slightly redder and towards white — same
                # dynamics as the original hardcoded 22->8 / 255->0 mapping
                c = self.colors["shimmer"]
                scale = float(msg.pop("scale", 0.0) or 0.0)
                palette = int(c.get("palette", -1))
                if 0 <= palette < len(SHIMMER_PALETTES):
                    # a palette instead: the pitch picks the point along it,
                    # the low notes at its dim end, the high ones at its bright
                    msg["hue"], msg["saturation"] = palette_colour(SHIMMER_PALETTES[palette], scale)
                else:
                    base = int(c["hue"]) * 255 // 360
                    msg["hue"] = max(0, base - int(14 * scale))
                    msg["saturation"] = int(int(c["saturation"]) * (1.0 - scale) + 0.5)
            elif cmd in ("keyboard_midi", "aubio_midi"):
                c = self.colors["midi"]
                msg["hue"] = int(c["hue"]) * 255 // 360  # degrees -> FastLED 0-255
                msg["saturation"] = int(c["saturation"])
            else:
                return line
            return json.dumps(msg)
        except Exception:
            return line

    def _music_socket_server(self):
        if os.path.exists(_MUSIC_SOCK):
            os.unlink(_MUSIC_SOCK)
        server = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        server.bind(_MUSIC_SOCK)
        os.chmod(_MUSIC_SOCK, 0o660)
        server.listen(8)
        logger.info("Music socket listening on %s", _MUSIC_SOCK)
        while self._running:
            try:
                conn, _ = server.accept()
            except Exception:
                break
            threading.Thread(target=self._handle_music_client, args=(conn,), daemon=True).start()

    # ------------------------------------------------------------------
    # Sending
    # ------------------------------------------------------------------

    def _local_ip(self) -> str | None:
        """This pi's address on whichever network is currently up.

        The route trick is the reliable one when there is a route to the
        internet. In AP fallback mode there is none — ipv4.method is shared, so
        nothing forwards — and it raises. wlan0's own address is the answer
        there, and it is the address clients will reach us on either way."""
        try:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.connect(("8.8.8.8", 80))
            ip = s.getsockname()[0]
            s.close()
            return ip
        except Exception:
            pass
        try:
            out = subprocess.run(["ip", "-4", "-o", "addr", "show", "wlan0"],
                                 capture_output=True, text=True, timeout=3).stdout
            # "3: wlan0    inet 10.42.0.1/24 brd ... scope global ..."
            for field in out.split():
                if "/" in field and field.count(".") == 3:
                    return field.split("/")[0]
        except Exception as exc:
            logger.warning("Could not read wlan0 address: %s", exc)
        return None

    def current_ssid(self) -> str | None:
        """The SSID wlan0 is associated with, or the one it is serving in AP mode.

        Both readable without privileges, unlike the passwords — which is why
        those come from _OTA_NETWORKS rather than from NetworkManager."""
        for args in (["iwgetid", "-r"],
                     ["nmcli", "-t", "-f", "active,ssid", "dev", "wifi"]):
            try:
                out = subprocess.run(args, capture_output=True, text=True, timeout=3).stdout.strip()
            except Exception:
                continue
            if not out:
                continue
            if args[0] == "iwgetid":
                return out.splitlines()[0].strip()
            for line in out.splitlines():
                if line.startswith("yes:"):
                    return line.split(":", 1)[1].strip()
        return None

    def ota_network(self) -> tuple[str | None, str | None, str | None]:
        """(ssid, password, url) for an OTA right now, any of them None if unknown."""
        ssid = self.current_ssid()
        password = _OTA_NETWORKS.get(ssid) if ssid else None
        ip = self._local_ip()
        # nginx proxies :80 to uvicorn on :8080, so no port here
        url = f"http://{ip}/firmware.bin" if ip else None
        return ssid, password, url

    def _send_ota_url(self):
        """Tell the master where the firmware lives and which network to fetch it on.

        Sent on every connect, and again just before an OTA — the pi can move
        between WLIAN and its own AP while the master stays up, and a board sent
        to the wrong network is a board that leaves the mesh and does not come
        back."""
        ssid, password, url = self.ota_network()

        if url:
            self.send({"cmd": "set_ota_url", "url": url})
            logger.info("Sent OTA URL to master: %s", url)
        else:
            logger.warning("Could not detect Pi IP — master keeps its previous OTA URL")

        if ssid and password is not None:
            self.send({"cmd": "set_ota_wifi", "ssid": ssid, "password": password})
            logger.info("Sent OTA network to master: %s", ssid)
        elif ssid:
            # a network nobody put a password in for: sending the SSID with an
            # empty one would send every board off to fail an association
            logger.warning("On '%s', which has no known password — not sending an OTA network. "
                           "Add it to _OTA_NETWORKS or set the env var for it.", ssid)
        else:
            logger.warning("Could not read the current SSID — not sending an OTA network")

    @property
    def is_connected(self) -> bool:
        return self._serial is not None and self._serial.is_open

    def send(self, payload: dict):
        """Enqueue a command for the reader thread to write — never blocks the event loop."""
        cmd = payload.get("cmd") if isinstance(payload, dict) else None
        if cmd in WAITING_LASTING:
            self.waiting_held_until = float("inf")
        elif cmd in WAITING_TIMED:
            self.waiting_held_until = max(self.waiting_held_until, time.monotonic() + WAITING_TIMED_S)
        elif cmd == "animation_off":
            self.waiting_held_until = 0.0
        try:
            line = json.dumps(payload) + "\n"
            self._send_queue.put_nowait(line)
            logger.debug("TX → %s", line.strip())
            self._append_log(line.strip(), "TX")
        except queue.Full:
            logger.warning("Send queue full, dropping: %s", payload)

    def send_line(self, line: str):
        """Enqueue a pre-serialized JSON line from a music client. Hot path — skips
        the disk/SSE log to avoid churn at 30 Hz plus keyboard bursts."""
        if not line.endswith("\n"):
            line += "\n"
        try:
            self._send_queue.put_nowait(line)
        except queue.Full:
            return  # music is a continuous stream; a dropped frame is harmless
        # resume edge: first music after a long idle → installation_active event
        # (the old serial_mux emitted this; the mesh relay in main.py listens for it)
        now = time.monotonic()
        last = self._last_music_time
        self._last_music_time = now
        if last == 0.0 or now - last > _IDLE_RESUME_SECONDS:
            idle = int(now - last) if last else None
            self._dispatch({"event": "installation_active", "idleSeconds": idle})

    # ------------------------------------------------------------------
    # Subscriptions (for SSE fan-out)
    # ------------------------------------------------------------------

    def subscribe(self) -> asyncio.Queue:
        q: asyncio.Queue = asyncio.Queue(maxsize=256)
        with self._subscribers_lock:
            self._subscribers.append(q)
        return q

    def unsubscribe(self, q: asyncio.Queue):
        with self._subscribers_lock:
            self._subscribers.remove(q)

    # ------------------------------------------------------------------
    # Serial log buffer
    # ------------------------------------------------------------------

    def subscribe_log(self) -> tuple[list[str], asyncio.Queue]:
        """Return buffered lines so far + a live queue for new lines."""
        q: asyncio.Queue = asyncio.Queue(maxsize=1000)
        with self._subscribers_lock:
            snapshot = list(self._log_buffer)
            self._log_subscribers.append(q)
        return snapshot, q

    def unsubscribe_log(self, q: asyncio.Queue):
        with self._subscribers_lock:
            try:
                self._log_subscribers.remove(q)
            except ValueError:
                pass

    def _append_log(self, line: str, direction: str = "RX"):
        # ts is the Pi clock so log timing survives master reboots
        entry = {"dir": direction, "line": line, "ts": time.time()}
        with self._subscribers_lock:
            self._log_buffer.append(entry)
            subs = list(self._log_subscribers)
        if self._log_file:
            self._log_file.write(f"{time.strftime('%H:%M:%S')} {direction} {line}\n")
        for q in subs:
            try:
                self._loop.call_soon_threadsafe(q.put_nowait, entry)
            except (asyncio.QueueFull, AttributeError):
                pass

    # ------------------------------------------------------------------
    # Request/response helpers (wait for a specific event type)
    # ------------------------------------------------------------------

    async def request(self, cmd: dict, response_event: str, timeout: float = 5.0) -> dict | None:
        fut: asyncio.Future = self._loop.create_future()
        self._event_listeners[response_event].append(fut)
        self.send(cmd)
        try:
            return await asyncio.wait_for(fut, timeout)
        except asyncio.TimeoutError:
            logger.warning("Timeout waiting for event '%s'", response_event)
            return None
        finally:
            try:
                self._event_listeners[response_event].remove(fut)
            except ValueError:
                pass

    # ------------------------------------------------------------------
    # Background reader
    # ------------------------------------------------------------------

    @staticmethod
    def _get_master_port() -> str | None:
        if _MASTER_PORT:
            return _MASTER_PORT
        # single ESP32 now, so the Espressif by-id glob matches exactly one device
        matches = sorted(glob.glob(_PORT_GLOB))
        return matches[0] if matches else None

    def _writer(self):
        """Drain the send queue the moment something is enqueued. Runs on its own
        thread so TX never waits for readline() to time out — critical for the
        30 Hz music stream. One reader + one writer thread is pyserial-safe."""
        while self._running:
            try:
                line_out = self._send_queue.get(timeout=0.5)
            except queue.Empty:
                continue
            ser = self._serial
            if ser is None or not ser.is_open:
                continue  # not connected (or port released for flashing) — drop
            try:
                ser.write(line_out.encode())
            except Exception:
                pass  # reader thread owns reconnect handling

    def _reader(self):
        import time as _time

        RECONNECT_DELAY = 3.0

        while self._running:
            # --- wait if paused for external tool (e.g. firmware flash) ---
            while self._running and self._pause_reconnect:
                _time.sleep(0.5)

            if not self._running:
                break

            # --- open master serial port ---
            port = self._get_master_port()
            if not port:
                logger.warning("Master port unknown, retrying in %.0fs", RECONNECT_DELAY)
                self._emit_serial_status(False)
                _time.sleep(RECONNECT_DELAY)
                continue
            try:
                ser = serial.Serial(port, self._baud, timeout=1, write_timeout=1)
                self._serial = ser
                logger.info("Connected to master device on %s", port)
            except Exception as exc:
                logger.warning("Serial open failed (%s), retrying in %.0fs", exc, RECONNECT_DELAY)
                self._emit_serial_status(False)
                _time.sleep(RECONNECT_DELAY)
                continue

            # Drain boot noise for up to 2s. A genuine master reboot spews
            # ROM bootloader garbage here — but when only the pi's process
            # restarted (the master kept running the whole time), this window
            # sees real, valid JSON from the very first line. Discarding it
            # unconditionally silently ate the master's live traffic on every
            # reconnect, including one-shot lifecycle events (e.g. a sleep
            # test's own start/resync lines) that never come again. Dispatch
            # anything that actually parses; only true garbage gets dropped.
            deadline = _time.monotonic() + 2.0
            while self._running and _time.monotonic() < deadline:
                try:
                    raw = self._serial.readline()
                except Exception:
                    break
                if not raw:
                    continue
                line = raw.decode(errors="replace").strip()
                if not line:
                    continue
                try:
                    frame = json.loads(line)
                except json.JSONDecodeError:
                    continue  # actual boot noise
                self._append_log(line)
                self._dispatch_safe(frame, line)
            if not self._running:
                break
            self._serial.reset_input_buffer()
            self._connected_since = _time.monotonic()
            self._last_frame_time = 0.0  # reset so stale clock starts from connect
            self._emit_serial_status(True)
            self._send_ota_url()
            self._send_clock_and_schedule()
            self._send_speaker_delay()
            self._send_sound_speed()
            self._send_midi_params()
            self._send_drift()

            # --- read loop (TX happens on the dedicated writer thread) ---
            # Everything waiting in one read, split into lines here. readline()
            # fetches a byte per call and gives the GIL away between each, so the
            # 30 KB of a calibration's results outran it, the kernel stopped taking
            # data, and the master's USB driver threw away what it held. A line
            # still arriving waits in buf for the rest.
            buf = b""
            while self._running:
                try:
                    chunk = self._serial.read(self._serial.in_waiting or 1)
                    if not chunk:
                        continue
                    buf += chunk
                    *lines, buf = buf.split(b"\n")
                    if len(buf) > 65536:   # no newline in 64 KB is not a line
                        buf = b""
                    for raw in lines:
                        line = raw.decode(errors="replace").strip()
                        if not line:
                            continue
                        logger.debug("RX ← %s", line)
                        self._append_log(line)
                        try:
                            frame = json.loads(line)
                        except json.JSONDecodeError:
                            continue
                        self._last_frame_time = _time.monotonic()
                        self._dispatch_safe(frame, line)
                except Exception as exc:
                    # pyserial can raise raw OSError/TypeError when the port is
                    # closed under a blocked readline (flash, usb re-enumeration) —
                    # treat everything as a disconnect or the thread spins forever
                    logger.error("Serial disconnected: %s — reconnecting in %.0fs", exc, RECONNECT_DELAY)
                    self._emit_serial_status(False)
                    try:
                        self._serial.close()
                    except Exception:
                        pass
                    _time.sleep(RECONNECT_DELAY)
                    break

    def _dispatch_safe(self, frame, line: str):
        # The master drops bytes when the pi falls behind, and a line with a
        # chunk cut out can still parse: '{"event":10,"slot":0,...}', or a bare
        # number. That is one bad line. Raising here used to look like a lost
        # port to the read loop, and the reconnect threw away the next 5 s of
        # traffic — a whole calibration burst.
        if not isinstance(frame, dict) or not isinstance(frame.get("event", ""), str):
            return
        try:
            self._dispatch(frame)
        except Exception as exc:
            logger.warning("Dropped a frame that broke dispatch (%s): %.120s", exc, line)

    def _dispatch(self, frame: dict):
        if self._loop is None:
            return
        event_name = frame.get("event", "")

        # one-shot clock negotiation per connect (see _send_clock_and_schedule)
        if event_name == "system_info" and not self._clock_negotiated:
            self._clock_negotiated = True
            self._negotiate_clock(frame)

        if event_name.startswith("sleep_test_"):
            self._record_sleep_test_event(event_name, frame)

        # resolve request/response futures
        listeners = self._event_listeners.get(event_name, [])
        for fut in list(listeners):
            if not fut.done():
                self._loop.call_soon_threadsafe(fut.set_result, frame)

        # health monitor decides what to forward to T-Beam
        if self._health:
            self._health.ingest(frame)

        # fan out to SSE subscribers
        with self._subscribers_lock:
            subs = list(self._subscribers)
        for q in subs:
            try:
                self._loop.call_soon_threadsafe(q.put_nowait, frame)
            except asyncio.QueueFull:
                logger.warning("SSE queue full, dropping frame")


# module-level singleton
bridge = SerialBridge()
