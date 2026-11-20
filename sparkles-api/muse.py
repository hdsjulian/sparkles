"""
muse.py — Muse 2 headband → values you can drive lights with.

Connects to a Muse 2 over BLE, decodes the raw EEG / PPG / IMU streams itself
(no LSL, no muselsl) and emits a handful of normalised numbers a few times a
second:

  settle                        0..1, how far this visitor has actually settled
  delta/theta/alpha/beta/gamma  relative band power, each 0..1, summing to 1
  calm / focus                  auto-ranged 0..1 — the two worth mapping to hue
  motion / pitch / roll         head movement from the accelerometer
  blink                         frontal blink event, good for a one-off flash
  bpm                           heart rate from the PPG sensor (--ppg)
  contact                       how many of the 4 electrodes look attached
  worn                          on a head right now, with a short hold

`settle` is the one meant to drive an installation. Putting the headband on
starts a session, and once the brain signal is steady the score follows how
calm the visitor is right now (--model follow), or keeps climbing for as long
as they stay above the calm point (--model build). Taking it off for
SESSION_DROP seconds forgets them. The run itself never ends: it scans for the headband, stays connected
while it is switched on, and connects again when it comes back, so switching
the headband on and putting it on is all a visitor has to do.

Each signal — alpha (relaxed wakefulness), beta (active thinking), theta (deep
meditation), heart rate, stillness and jaw tension — is scored on one scale
for everybody, 0.5 being someone sitting quietly (ABSOLUTE), or against the
visitor's own arrival level (--reference arrival). Evidence is their average,
weighted from the Brain page: the calmer, the brighter. Brain waves weigh as
much as the body by default: sitting still while concentrating on a game reads
as calm to stillness and the jaw, while jumping or shouting has to dim the
lamps whatever the brain waves say. Closing your eyes raises alpha, and so the
light; that is a real brain-wave effect, not a trick.

The arrival baseline is only learned once the brain signal is steady: enough
electrodes in contact for a while, their level no longer falling as they
settle onto the skin. Learned straight away it caught the headband going on,
and anything after that looked calm.

Install:
    pip install bleak numpy

Run:
    python muse.py --scan          # find the headband, print its address
    python muse.py                 # live meters in the terminal
    python muse.py --json          # one JSON object per line, for piping

Type `reset` and enter while it runs to learn the baseline again, or
`set up 0.2` (start, up, down, calm, range or fit) or `set model build` to change
the lamp curve on the fly.

The headband must not be connected to the Muse phone app at the same time, and
on macOS the terminal needs Bluetooth permission (System Settings → Privacy).
"""

import argparse
import asyncio
import fcntl
import glob
import json
import logging
import math
import os
import queue
import re
import shutil
import signal
import struct
import subprocess
import sys
import threading
import time
from collections import deque

import numpy as np
from bleak import BleakClient, BleakScanner

logging.basicConfig(
    level=logging.INFO,
    format="%(asctime)s %(levelname)s %(message)s",
)
log = logging.getLogger("muse")
writer = None          # set in main(); stdout never written from the event loop

EEG_FS = 256.0          # EEG sample rate, fixed by the headband
PPG_FS = 64.0           # PPG sample rate
ACC_FS = 52.0           # accelerometer sample rate
RETRY_DELAY = 3.0
KEEPALIVE = 5.0         # must beat the headband's ~7.5s control-idle timeout
CONNECT_TIMEOUT = 20.0  # BlueZ can sit in Connect() long past bleak's own timeout
LOCK_PATH = "/tmp/sparkles-muse.lock"
LOCK_WAIT = 12.0        # a session that was just stopped may still be tearing down
BLUETOOTHCTL = "bluetoothctl"
SETUP_TIMEOUT = 20.0    # subscribing to seven characteristics, one at a time

EEG_LSB      = 0.48828125   # µV per count, 12 bits over a 2 mVpp range
ACCEL_SCALE  = 0.0000610352 # g per count
GYRO_SCALE   = 0.0074768    # deg/s per count

# Contact thresholds, on the 2-44Hz amplitude (see channel_amplitude). These
# are starting guesses, not measurements — tune them with --flat-uv/--railed-uv
# against what your own headband actually reports.
FLAT_UV    = 5.0    # below this the electrode isn't on skin
RAILED_UV  = 900.0  # above it something is very wrong with the contact
# 30-45 Hz power (channel_noise) under which an ear electrode means a head: 5e4-
# 2.5e5 on one, jaw clenched included, 2.6e6-2.7e7 lying on a table. The second
# ear may read up to three times this and still count (1e6 has been seen on a
# head, 4e6 lifted). Not used on the forehead, which reads 1e4-1e7 on a head.
NOISY_POWER = 1e6
FOREHEAD_UV = 1500.0    # forehead level limit; 1100 uV seen there on a head
BLINK_UV   = 110.0  # frontal excursion that counts as a blink
BLINK_HOLD = 0.30   # refractory, seconds

BANDS = {
    "delta": (1.0, 4.0),
    "theta": (4.0, 8.0),
    "alpha": (8.0, 13.0),
    "beta":  (13.0, 30.0),
    "gamma": (30.0, 44.0),
}

# Jaw/temple muscle tension. Sits below mains hum so no notch filter is needed,
# and the temporal electrodes sit right over the temporalis.
EMG_BAND = (30.0, 45.0)
TEMPORAL = ("TP9", "TP10")

SETTLE_CONTACT = 2      # electrodes needed before a session counts as running
SESSION_DROP = 15.0     # seconds off a head before the visitor is forgotten
OFF_HEAD_HOLD = 3.0     # seconds off a head before the lamps are let go
# Seconds the link can be down before the visitor counts as gone. A reconnect
# is a retry wait, a full scan, connect, four acked commands and a window of
# fresh samples — 16-19s when it goes well, so SESSION_DROP reset everyone.
# This covers one failed attempt on top of a good one.
LINK_GRACE = 60.0
QUICK_RETRIES = 5       # connects lost to BlueZ's race, retried without a rescan
# What a lost race looks like from here. The first comes out of connect; the
# other two out of setup a moment later, when the link came up half-made.
RACE_ERRORS = ("failed to discover services",
               "Service Discovery has not been performed", "Unlikely Error")
SCORE_LOG = 10.0        # seconds between score lines in the log
GLITCH_AFTER = 10.0     # a link up this long that drops is reconnected at once
PULSE_CLEAR = 20.0      # pulse clarity of a head; a table reads 2-9 (see _alive)
MOVING = 0.0035         # accelerometer spread, g, a table never reaches (0.0023)
# A steady brain signal, before the baseline is learned: this many electrodes
# in contact for this long, their level within STEADY_DRIFT between the two
# halves of it rather than still falling as they settle onto the skin.
STEADY_CHANNELS = 3
STEADY_FOR = 10.0
STEADY_DRIFT = 1.25
MODELS = ("follow", "build")
REFERENCES = ("absolute", "arrival")
# On the absolute scale a visitor's calm point moves --fit of the way toward
# where their evidence sat over their first FIT_FOR seconds, FIT_LIMIT at most.
# Of the first five visits logged on the Zero one sat at 0.66 and lit the room,
# the rest at 0.33-0.56: a tense jaw or ear electrodes on hair read 5-25 times
# the seated temple level, a nervous heart 77-89 bpm, their alpha half as strong.
FIT_FOR = 20.0
FIT_LIMIT = 0.2
# The absolute scale: what someone sitting quietly at a desk reads, from the
# desk and talk recordings of 2026-10-25 and 27. Each signal scores 0.5 there,
# and a step better or worse (a doubling, or 8 bpm) moves it to 0.73 or 0.27.
# alpha, beta and theta are shares of the three together: delta, mostly blinks
# and movement, was 40-90% of all four and swamped them.
ABSOLUTE = {
    # name: (seated level, better when lower, ratio, step)
    "alpha": (0.27,  False, True,  1.0),    # 0.23-0.30 at a desk
    "beta":  (0.15,  True,  True,  1.0),    # 0.08-0.30
    "theta": (0.55,  False, True,  1.0),    # 0.37-0.67
    "bpm":   (66.0,  True,  False, 8.0),    # 63-66
    "still": (0.005, True,  True,  1.0),    # 0.003-0.006 g sitting, past 0.012 moving
    "emg":   (2e4,   True,  True,  1.0),    # 1.3-2.1e4, past 1e5 talking
}


def _uuid(short: int) -> str:
    return f"273e{short:04x}-4c4d-454d-96be-f03bac821358"


CONTROL   = _uuid(0x0001)
EEG_CHANS = {"TP9": _uuid(0x0003), "AF7": _uuid(0x0004),
             "AF8": _uuid(0x0005), "TP10": _uuid(0x0006)}
ACCEL     = _uuid(0x000A)
TELEMETRY = _uuid(0x000B)
PPG_IR    = _uuid(0x0010)   # infrared channel, cleanest pulse of the three

FRONTAL = ("AF7", "AF8")

parser = argparse.ArgumentParser(description="Muse 2 → light-control values")
parser.add_argument("--address",  default=None,
                    help="BLE address/UUID of the headband (default: scan for one)")
parser.add_argument("--scan",     action="store_true",
                    help="List nearby Muse headbands and exit")
parser.add_argument("--json",     action="store_true",
                    help="Emit one JSON object per line instead of meters")
parser.add_argument("--rate",     type=float, default=10.0,
                    help="Output updates per second (default 10)")
parser.add_argument("--window",   type=float, default=2.0,
                    help="FFT window in seconds (default 2.0, longer = steadier)")
parser.add_argument("--smooth",   type=float, default=0.3,
                    help="EMA factor for band powers, 0..1 (lower = smoother)")
parser.add_argument("--ppg",      action="store_true",
                    help="Also stream PPG and report heart rate")
parser.add_argument("--reference", choices=REFERENCES, default="absolute",
                    help="absolute: every visitor on the same scale, 0.5 being someone "
                         "sitting quietly. arrival: against how this visitor was over "
                         "their first --anchor seconds (default absolute)")
parser.add_argument("--anchor",   type=float, default=40.0,
                    help="With --reference arrival, seconds of a new session spent "
                         "learning the visitor's arrival level, while settle comes up "
                         "to --start (default 40)")
parser.add_argument("--calm",     type=float, default=0.5,
                    help="The calm point: evidence at which the lamps sit at --start, "
                         "in their middle colour. Calmer, they grow brighter and "
                         "whiter, tenser dimmer and redder (default 0.5)")
parser.add_argument("--range",    type=float, default=0.25,
                    help="follow: evidence this far above the calm point lights the "
                         "lamps fully, as far below it leaves a faint red glow "
                         "(default 0.25)")
parser.add_argument("--fit",      type=float, default=0.0,
                    help="With --reference absolute, how far each visitor's calm point "
                         "moves toward where their evidence sat over their first "
                         f"{FIT_FOR:.0f}s, 0..1: 0 the same for everybody, 1 all the way, "
                         f"{FIT_LIMIT} at most (default 0)")
parser.add_argument("--start",    type=float, default=0.3,
                    help="Settle at the calm point; with --reference arrival also "
                         "where a session starts once the baseline is learned "
                         "(default 0.3)")
parser.add_argument("--model",    choices=MODELS, default="follow",
                    help="follow: the lamps sit at a brightness that matches how calm "
                         "the visitor is right now. build: they keep climbing while "
                         "the visitor stays above the calm point (default follow)")
parser.add_argument("--up",       type=float, default=0.1,
                    help="Increase factor: the share of the way up closed per second "
                         "— to full at perfect evidence (build), to where the "
                         "visitor's calm points (follow) (default 0.1, halfway in 7 s)")
parser.add_argument("--down",     type=float, default=0.15,
                    help="Degradation factor: the same on the way down (default "
                         "0.15, halfway in 4.6 s)")
parser.add_argument("--pulse",    type=float, default=0.0,
                    help="Each heartbeat flares the lamps by this share of their "
                         "brightness, 0 for none (default 0). Needs --ppg")
parser.add_argument("--pulse-lead", type=float, default=0.2,
                    help="Seconds ahead of each expected beat the flare is sent, so "
                         "it lands on the beat through the lamps' delay (default 0.2)")
parser.add_argument("--waiting-glow", type=float, default=0.2,
                    help="While the headband is switched on and nobody wears it, the "
                         "lamps pulse a slow blue at this share of the bridge's full "
                         "brightness, so it can be told from worn; 0 leaves them dark "
                         "(default 0.2)")
parser.add_argument("--weights",  default=None,
                    help="How much each signal counts, e.g. alpha=2,beta=1,theta=0,"
                         "bpm=1,still=1,emg=1 (default: those, the Balanced preset)")
parser.add_argument("--flat-uv",  type=float, default=FLAT_UV,
                    help=f"Below this 2-44Hz amplitude an electrode counts as "
                         f"detached (default {FLAT_UV})")
parser.add_argument("--railed-uv", type=float, default=RAILED_UV,
                    help=f"Above this it counts as bad contact (default {RAILED_UV})")
parser.add_argument("--noisy",    type=float, default=NOISY_POWER,
                    help=f"30-45 Hz power above which an electrode is in the air, "
                         f"not on skin (default {NOISY_POWER:.0e})")
parser.add_argument("--preset",   default=None,
                    help="Override the headband preset (default p50 with --ppg, else p21)")
parser.add_argument("--adapter",  default="auto",
                    help="Bluetooth adapter to use, e.g. hci0, or auto (default): a "
                         "USB dongle whenever one is plugged in, else the built-in")
parser.add_argument("--no-reconnect", action="store_true",
                    help="Exit on disconnect instead of retrying")
parser.add_argument("--soak",     type=float, default=None, metavar="MINUTES",
                    help="Run for this long, then stop and print the stability "
                         "summary — the number to compare before and after a change")
args = parser.parse_args()

PRESET = args.preset or ("p50" if args.ppg else "p21")
# How much each signal counts toward evidence, changed live from the Brain page.
# The body weighs as much as the brain waves, so jumping or shouting dims the
# lamps as surely as relaxing brightens them.
WEIGHTS = {"alpha": 2.0, "beta": 1.0, "theta": 0.0, "bpm": 1.0, "still": 1.0, "emg": 1.0}
for pair in (args.weights or "").split(","):
    name, _, value = pair.partition("=")
    if name.strip() in WEIGHTS and value.strip():
        WEIGHTS[name.strip()] = float(value)
FLAT_UV = args.flat_uv
RAILED_UV = args.railed_uv
NOISY_POWER = args.noisy


def _cmd(text: str) -> bytes:
    """Muse control frames are a length byte, the ASCII command, then newline."""
    return bytes([len(text) + 1, *text.encode("ascii"), 0x0A])


def _unpack_eeg(packet: bytes):
    """20 bytes: uint16 packet index, then 12 samples packed 12 bits each."""
    bits = int.from_bytes(packet[2:20], "big")
    raw = [(bits >> (12 * (11 - i))) & 0xFFF for i in range(12)]
    return [(v - 2048) * EEG_LSB for v in raw]


def _unpack_imu(packet: bytes, scale: float):
    """20 bytes: uint16 index, then 3 samples of int16 x/y/z."""
    vals = struct.unpack(">9h", packet[2:20])
    return [tuple(v * scale for v in vals[i:i + 3]) for i in (0, 3, 6)]


def _unpack_ppg(packet: bytes):
    """20 bytes: uint16 index, then 6 samples of uint24."""
    return [int.from_bytes(packet[2 + 3 * i:5 + 3 * i], "big") for i in range(6)]


class AutoRange:
    """Maps a value to 0..1 against a slowly-decaying observed min/max, so the
    output uses the whole LED range instead of hugging the middle."""

    def __init__(self, decay=0.9995):
        self.lo = None
        self.hi = None
        self.decay = decay

    def __call__(self, x: float) -> float:
        if self.lo is None:
            self.lo = self.hi = x
        self.lo = min(self.lo, x)
        self.hi = max(self.hi, x)
        mid = 0.5 * (self.lo + self.hi)          # let the envelope relax back in
        self.lo = mid + (self.lo - mid) * self.decay
        self.hi = mid + (self.hi - mid) * self.decay
        span = self.hi - self.lo
        return 0.5 if span < 1e-9 else min(1.0, max(0.0, (x - self.lo) / span))


class Stability:
    """The numbers that say whether the link holds: how much of the time it was
    up, how often it fell over, and why connects failed. Eyeballing log lines
    across runs never settled that; one uptime figure does."""

    def __init__(self):
        self.started = time.monotonic()
        self.attempts = 0
        self.failures = {}          # "phase: reason" -> count
        self.sessions = []          # length of every link, seconds
        self.drops = 0              # links the headband or BlueZ ended, not us
        self.stalls = 0
        self._up = 0.0
        self.up_since = None

    def attempt(self):
        self.attempts += 1

    def failed(self, phase, exc):
        reason = str(exc).strip() or type(exc).__name__
        key = f"{phase}: {reason[:60]}"
        self.failures[key] = self.failures.get(key, 0) + 1

    def connected(self):
        self.up_since = time.monotonic()

    def disconnected(self, dropped):
        if self.up_since is not None:
            length = time.monotonic() - self.up_since
            self._up += length
            self.sessions.append(length)
            self.up_since = None
        if dropped:
            self.drops += 1

    def up_total(self, now):
        return self._up + (now - self.up_since if self.up_since is not None else 0.0)

    def summary(self):
        now = time.monotonic()
        total = now - self.started
        up = self.up_total(now)
        lengths = sorted(self.sessions + ([now - self.up_since] if self.up_since else []))
        lines = [f"stability over {total / 60:.1f} min: link up {100 * up / total:.1f}% of the time"
                 if total > 0 else "stability: no time elapsed"]
        if lengths:
            mid = lengths[len(lengths) // 2]
            lines.append(f"  {len(lengths)} link(s): longest {lengths[-1]:.0f}s, "
                         f"shortest {lengths[0]:.0f}s, median {mid:.0f}s")
        every = f", one every {total / 60 / self.drops:.1f} min" if self.drops else ""
        lines.append(f"  {self.drops} drop(s){every}")
        failed = sum(self.failures.values())
        lines.append(f"  {self.attempts} connect attempt(s), {failed} failed"
                     + "".join(f"\n    {k} ×{n}" for k, n in
                               sorted(self.failures.items(), key=lambda kv: -kv[1])))
        lines.append(f"  {self.stalls} event loop stall(s)")
        for line in lines:
            log.info(line)


async def _stability_report(stability, every=60.0):
    """One line a minute, so a long run shows its trend as it goes — but only
    a minute in which a link dropped or a connect failed. The run never ends
    now, and a steady minute, up or scanning, says nothing new."""
    last_t = time.monotonic()
    last_up, last_drops, last_fail = 0.0, 0, 0
    while True:
        await asyncio.sleep(every)
        now = time.monotonic()
        up = stability.up_total(now)
        fails = sum(stability.failures.values())
        if stability.drops == last_drops and fails == last_fail:
            last_t, last_up = now, up
            continue
        log.info("stability: link up %.0fs of the last %.0fs, %d drop(s), %d failed connect(s)",
                 up - last_up, now - last_t, stability.drops - last_drops, fails - last_fail)
        last_t, last_up, last_drops, last_fail = now, up, stability.drops, fails


class FrameWriter:
    """stdout, written from its own thread.

    print() from inside the event loop looks harmless until the reader is slow:
    the pipe fills, the write blocks, and it takes the whole loop down with it —
    no BLE notifications serviced, no keepalive sent. That showed up as the
    packet rate collapsing to 0 and then bursting to 112/s (above the headband's
    physical maximum) when the pipe finally drained, with the link timing out
    because we had stopped talking. Frames are cheap and continuous, so dropping
    a few beats stalling the radio."""

    def __init__(self):
        self.q = queue.Queue(maxsize=32)
        self.dropped = 0
        threading.Thread(target=self._run, daemon=True, name="stdout").start()

    def _run(self):
        while True:
            line = self.q.get()
            try:
                sys.stdout.write(line)
                sys.stdout.flush()
            except Exception:
                return

    def write(self, line: str):
        try:
            self.q.put_nowait(line)
        except queue.Full:
            self.dropped += 1


async def _loop_lag_watch(stability):
    """The same loop services BLE notifications, so a stall here is a stall
    there. Measure it rather than infer it from the packet rate."""
    while True:
        t = time.monotonic()
        await asyncio.sleep(0.1)
        lag = time.monotonic() - t - 0.1
        if lag > 0.4:
            stability.stalls += 1
            log.warning("event loop stalled %.2fs — BLE notifications were not "
                        "serviced during that time", lag)


class Baseline:
    """One channel's arrival level for one visitor.

    Learned during the anchor window and then left alone. A baseline that kept
    chasing the signal would cancel out the very drift it exists to measure —
    settle down for five minutes and a rolling baseline would quietly decide
    that was your normal and take the lights away again.

    Power-like channels are compared as ratios (ratio=True): twice what the
    visitor arrived with is one step tenser, half is one step calmer, whatever
    the absolute level. A step is how much the channel wobbled while it was
    learned, but never less than `floor`. Without that floor a measure that
    barely moves over the anchor window — stillness is averaged over 12 s —
    scored a breath more movement than at arrival as total tension, and
    evidence sat at 0.1 for a whole session."""

    def __init__(self, better_when_lower=True, ratio=False, floor=1.0):
        self.lower = better_when_lower
        self.ratio = ratio
        self.floor = floor          # in doublings when ratio, else in units
        self.samples = []
        self.med = None
        self.scale = 1.0

    @classmethod
    def fixed(cls, level, better_when_lower, ratio, step):
        """Not learned at all: a level on the absolute scale, and its step."""
        b = cls(better_when_lower, ratio=ratio, floor=step)
        b.med, b.scale = b._value(level), step
        return b

    def _value(self, x):
        return math.log2(max(float(x), 1e-12)) if self.ratio else float(x)

    def observe(self, x):
        if self.med is None and x is not None:
            self.samples.append(self._value(x))

    def freeze(self) -> bool:
        if len(self.samples) < 5:
            return False
        a = np.asarray(self.samples, dtype=float)
        self.med = float(np.median(a))
        mad = float(np.median(np.abs(a - self.med)))
        # MAD, not stddev: one jaw clench during the anchor window shouldn't
        # define the scale for the whole visit.
        self.scale = max(mad * 1.4826, self.floor, 1e-9)
        self.samples = []
        return True

    def arrival(self):
        """The learned level in the channel's own units, for the log."""
        if self.med is None:
            return None
        return 2 ** self.med if self.ratio else self.med

    def score(self, x):
        """0..1, sitting at 0.5 when the visitor is exactly where they arrived
        and rising as they move the right way."""
        if self.med is None or x is None:
            return None
        v = self._value(x)
        d = (self.med - v) if self.lower else (v - self.med)
        return 1.0 / (1.0 + math.exp(-max(-20.0, min(20.0, d / self.scale))))


def _lamp_target(evidence, calm):
    """follow's brightness for this much evidence: --start at the calm point,
    full --range above it and the faint glow --range below, straight lines
    between. Evidence rarely gets near 0 or 1, so a line over all of it would
    keep the lamps in a narrow band."""
    span = max(args.range, 0.01)
    if evidence >= calm:
        return min(1.0, args.start + (1.0 - args.start) * (evidence - calm) / span)
    return max(0.0, args.start * (1.0 - (calm - evidence) / span))


def _tone(level):
    """Where the lamps stand against the calm point, -1..1: -1 the faint glow,
    0 the calm point's brightness, 1 full. serial_bridge colours by it, red
    below the calm point and white above."""
    if level < args.start:
        return level / max(args.start, 1e-6) - 1.0
    return (level - args.start) / max(1.0 - args.start, 1e-6)


class Settle:
    """Turns the per-frame channels into one slow 0..1 score.

    Calm is measured on one absolute scale for everybody (--reference
    absolute), or against how calm this visitor was when they arrived
    (arrival). Against arrival, the lamps at a live test came up to the
    starting brightness for every visitor and stayed there: someone who sits
    down calm has nothing left to improve on.

    follow: the score eases toward a brightness that matches how calm the
    visitor is right now, so the room breathes with them — a little calmer, a
    little brighter, and back down when they tense up.

    build: rises only while the visitor is above the calm point, quickly at
    first and ever slower toward full, and falls the same way toward dark —
    fast enough that tensing up is visibly punished within a few seconds, slow
    enough that nobody can sprint it. The only way to win is to be patient.
    Left to run, though, it ends up at one end or the other: a minute a little
    under the calm point and it sat at dark through every calmer moment after,
    so the lamps looked switched rather than dimmed."""

    def __init__(self):
        self.last_t = None      # deliberately not cleared by reset()
        self.last = {}          # the latest channel values, for describe()
        self.reset()

    def reset(self):
        self.t0 = None
        self.level = 0.0
        self.frozen = False
        self.lost_since = None
        self.early = []         # evidence over the first FIT_FOR seconds
        self.usual = None       # and its median, where this visitor sits
        if args.reference == "absolute":
            # nothing to learn: everybody is scored on the same scale
            self.base = {n: Baseline.fixed(*ref) for n, ref in ABSOLUTE.items()}
            self.frozen = True
            return
        self.base = {
            "alpha": Baseline(False, ratio=True),   # relaxed wakefulness, up is calm
            "beta":  Baseline(True, ratio=True),    # active thinking, down is calm
            "theta": Baseline(False, ratio=True),   # deep meditation, up is calm
            "bpm":   Baseline(True, floor=5.0),     # heart rate, 5 bpm a step
            "still": Baseline(True, ratio=True),    # accelerometer spread
            "emg":   Baseline(True, ratio=True),    # jaw / temple tension
        }

    def calm_point(self) -> float:
        """--calm, moved --fit of the way toward where this visitor sits."""
        if self.usual is None or args.reference != "absolute":
            return args.calm
        shift = max(-FIT_LIMIT, min(FIT_LIMIT, self.usual - args.calm))
        return args.calm + args.fit * shift

    def describe(self) -> str:
        """Each channel's score with its value against arrival, for the log —
        so a session that will not light up says which channel held it down."""
        parts = []
        for name, b in self.base.items():
            x, base = self.last.get(name), b.arrival()
            if x is None or base is None:
                parts.append(f"{name} --")
            else:
                parts.append(f"{name} {b.score(x):.2f} ({x:.3g} vs {base:.3g})")
        return "  ".join(parts)

    def update(self, now: float, dt: float, live: bool, ch: dict,
               steady: bool = True) -> dict:
        if args.reference == "absolute":
            waves = sum(ch.get(b) or 0.0 for b in ("alpha", "beta", "theta"))
            if waves > 0:
                ch = {**ch, **{b: ch[b] / waves for b in ("alpha", "beta", "theta")
                               if ch.get(b) is not None}}
        self.last = ch
        # A gap in calls means the link was down. A few seconds of that is a
        # dropped connection, not a new person — only a long one starts over.
        gap = None if self.last_t is None else now - self.last_t
        self.last_t = now
        if gap is not None and gap > LINK_GRACE and self.t0 is not None:
            log.info("no data for %.0fs — starting a fresh visitor", gap)
            self.reset()
            self.last_t = now

        if not live:
            # Headband off or slipping. Bleed the level away, and once they have
            # really gone, forget them so the next visitor starts clean.
            if self.lost_since is None:
                self.lost_since = now
            self.level -= args.down * self.level * dt
            if now - self.lost_since > SESSION_DROP and self.t0 is not None:
                log.info("session ended — baselines reset for the next visitor")
                self.reset()
            return {"settle": self.level, "session": 0.0, "phase": "waiting"}

        self.lost_since = None
        if self.t0 is None:
            # on a head, but the electrodes are still settling: nothing learned
            # yet, the lamps stay at their faint glow
            if not steady:
                return {"settle": self.level, "session": 0.0, "phase": "settling"}
            if self.frozen:
                log.info("new session — brain signal steady, the lamps follow them now")
            else:
                log.info("new session — brain signal steady, learning their baseline "
                         "for %.0fs", args.anchor)
            self.t0 = now
        elapsed = now - self.t0

        if not self.frozen:
            for name, b in self.base.items():
                b.observe(ch.get(name))
            # bring the lamps up to the starting level while the baseline is
            # learned, rather than jumping there when it is done
            self.level = args.start * min(1.0, elapsed / max(args.anchor, 1e-9))
            if elapsed >= args.anchor:
                got = [n for n, b in self.base.items() if b.freeze()]
                self.frozen = True
                log.info("baseline set from %s — the lamps start listening now",
                         ", ".join(got) or "nothing usable")
            return {"settle": self.level, "session": elapsed, "phase": "anchor"}

        scored = {n: b.score(ch.get(n)) for n, b in self.base.items()}
        rounded = {k: (None if v is None else round(v, 3)) for k, v in scored.items()}
        # How calm each signal reads, averaged by the weights chosen on the
        # Brain page: the calmer, the brighter. A signal without a score yet,
        # or weighted 0, does not count.
        used = [(WEIGHTS.get(n, 0.0), v) for n, v in scored.items()
                if v is not None and WEIGHTS.get(n, 0.0) > 0]
        total = sum(w for w, _ in used)
        if not total:
            return {"settle": self.level, "session": elapsed, "phase": "live",
                    "evidence": None, "scores": rounded}
        evidence = sum(w * v for w, v in used) / total
        if self.usual is None and args.reference == "absolute":
            self.early.append(evidence)
            if elapsed >= FIT_FOR:
                self.usual = float(np.median(self.early))
                self.early = []
                log.info("this visitor sits at evidence %.2f — calm point %.2f",
                         self.usual, self.calm_point())
        calm = self.calm_point()

        if args.model == "follow":
            # --up and --down are the share of the way there closed per second,
            # so the lamps glide rather than track every wobble of the evidence
            target = _lamp_target(evidence, calm)
            rate = args.up if target > self.level else args.down
            self.level += (target - self.level) * (1.0 - math.exp(-rate * dt))
        else:
            # Scaled so both ends saturate at ±1. Each way closes a share of the
            # distance left rather than a fixed amount: the light answers a
            # visitor who is settling straight away and the last of it is slow
            # to earn, and tensing up dims a bright room fast but never quite to
            # dark. --up and --down are those shares per second at full
            # strength.
            calm = min(max(calm, 0.01), 0.99)
            gap = evidence - calm
            drift = gap / (1.0 - calm) if gap >= 0 else gap / calm
            drift = max(-1.0, min(1.0, drift))
            if drift >= 0:
                self.level += args.up * drift * (1.0 - self.level) * dt
            else:
                self.level += args.down * drift * self.level * dt
        self.level = max(0.0, min(1.0, self.level))
        return {"settle": self.level, "session": elapsed, "phase": "live",
                "evidence": evidence, "scores": rounded}


def _band_powers(x: np.ndarray) -> dict:
    """Mean spectral power per band. Mean (not sum) so wide bands aren't favoured."""
    x = x - x.mean()
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x)))) ** 2
    freqs = np.fft.rfftfreq(len(x), 1.0 / EEG_FS)
    out = {}
    for name, (lo, hi) in BANDS.items():
        mask = (freqs >= lo) & (freqs < hi)
        out[name] = float(spec[mask].mean()) if mask.any() else 0.0
    return out


def _pulse_clarity(ppg):
    """How plainly the PPG shows a heartbeat: the strongest 42-180 bpm peak
    against the median of 30-300 bpm. Only skin with blood under it has one."""
    if len(ppg) < int(PPG_FS * 6):
        return None
    x = np.asarray(ppg, dtype=float)
    i = np.arange(len(x))
    x = x - np.polyval(np.polyfit(i, x, 2), i)
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x)))) ** 2
    freqs = np.fft.rfftfreq(len(x), 1.0 / PPG_FS)
    band = (freqs >= 0.7) & (freqs <= 3.0)
    ref = (freqs >= 0.5) & (freqs <= 5.0)
    return float(spec[band].max() / max(float(np.median(spec[ref])), 1e-12))


def _alive(still, pulse):
    """A head, not a table: a heartbeat under the pulse sensor, or more movement
    than a table ever shows. Electrodes alone took a headband lying on a table
    for one on a head, for minutes. Recorded on a table: pulse 2-9, movement
    0.0021-0.0023 g. On a head: pulse 40-1450 sitting still, and while it blurs
    with the headband being put on or adjusted, movement 5-30 times a table's.
    Without pulse data the electrodes decide alone, as they used to."""
    if pulse is None:
        return True
    return pulse >= PULSE_CLEAR or (still is not None and still >= MOVING)


def _heart_rate(ppg: np.ndarray):
    """Dominant frequency in the 42–180 bpm range. Cheaper and far steadier than
    peak detection on a wrist-grade sensor. Bins are ~7 bpm apart at this window
    length, so interpolate around the peak or a pulsing LED visibly steps."""
    x = ppg.astype(float)
    x -= x.mean()
    spec = np.abs(np.fft.rfft(x * np.hanning(len(x))))
    freqs = np.fft.rfftfreq(len(x), 1.0 / PPG_FS)
    lo, hi = int(np.searchsorted(freqs, 0.7)), int(np.searchsorted(freqs, 3.0))
    if hi <= lo:
        return None
    k = lo + int(np.argmax(spec[lo:hi]))
    if 0 < k < len(spec) - 1:
        a, b, c = spec[k - 1], spec[k], spec[k + 1]
        denom = a - 2 * b + c
        if denom:
            k += max(-0.5, min(0.5, 0.5 * (a - c) / denom))
    return float(k * PPG_FS / len(x) * 60.0)


def _pulse_skew(x):
    """Which way up the sensor counts the pulse: it rises steeply and falls
    slowly, so the slope of a smoothed copy is skewed toward the rise."""
    xs = np.convolve(x, np.ones(5) / 5.0, mode="valid")
    d = np.diff(xs)
    sd = d.std()
    return float(np.mean(d ** 3)) / sd ** 3 if sd > 0 else 0.0


def _beat_phase(ppg, f, up=1.0):
    """The last peak of the pulse's fundamental at f Hz, as seconds before the
    window's last sample, the period, and the detrended window. up is the
    sensor's way up, which the fit is made on."""
    x = np.asarray(ppg, dtype=float)
    i = np.arange(len(x))
    x = x - np.polyval(np.polyfit(i, x, 2), i)          # the baseline's wander off
    t = i / PPG_FS
    w = 2.0 * math.pi * f
    phase = math.atan2(float(np.sum(up * x * np.sin(w * t))),
                       float(np.sum(up * x * np.cos(w * t))))
    period = 1.0 / f
    k = math.floor((t[-1] - phase / w) / period)
    return phase / w + k * period - t[-1], period, x


class Beats:
    """Each heartbeat, for a light that beats with the heart.

    Not picked out one by one: the pulse's own fall and its dicrotic notch
    are slopes of their own, and a detector that once took one for a beat
    then held the real one off. The beat is the pulse's fundamental instead,
    at the heart rate the spectrum gives, fitted over the last FIT_S seconds:
    the notch is a harmonic and the noise averages out. Its peak lags the
    pulse's rise by about a third of a period, which is taken off, so a beat
    is roughly the pulse reaching the forehead. The sensor counts the pulse
    one way up or the other; the rise is steep and the fall slow either way,
    so the slope's skew, remembered over many steps, says which. Packets
    arrive in bursts, so sample times come from a clock run at the sensor's
    rate and pulled gently toward arrival."""

    FIT_S = 3.0         # the window of the fit
    RATE_MEDIAN = 10    # steps the rate is steadied over: a harmonic must not win a step
    RISE = 0.3          # of a period, from the pulse's rise to the fundamental's peak

    def __init__(self, fs=PPG_FS):
        self.dt = 1.0 / fs
        self.clock = None       # time of the last sample
        self.rates = []
        self.skew = 0.0
        self.up = 1.0
        self.last = None        # the last beat
        self.ibi = None

    def arrived(self, n, now):
        """n samples just came in, the last of them now."""
        if self.clock is None or abs(self.clock + n * self.dt - now) > 0.15:
            self.clock = now                   # fresh, or packets were lost
        else:
            self.clock += n * self.dt + (now - (self.clock + n * self.dt)) * 0.1

    def update(self, ppg, bpm):
        """With the spectrum's rate and the samples so far: the beat just
        passed as (time, interval), or None while the last one stands."""
        need = int(self.FIT_S / self.dt)
        if not bpm or self.clock is None or len(ppg) < need:
            return None
        self.rates = (self.rates + [bpm])[-self.RATE_MEDIAN:]
        off, period, x = _beat_phase(np.asarray(ppg)[-need:], float(np.median(self.rates)) / 60.0, self.up)
        self.skew += (_pulse_skew(x) - self.skew) * 0.1
        if abs(self.skew) > 0.1:
            self.up = 1.0 if self.skew > 0 else -1.0
        t = self.clock + off - self.RISE * period
        if self.last is None:
            self.last = t
            return None
        since = t - self.last
        if since < 0.5 * period:
            return None                  # the same beat, or the fit wobbling
        self.last = t
        if since > 1.5 * period:
            self.ibi = None              # lost the thread: start again quietly
            return None
        self.ibi = period
        return t, period


RECORD_DIR = os.environ.get("SPARKLES_RECORDINGS",
                            os.path.join(os.path.dirname(os.path.abspath(__file__)), "recordings"))
RECORD_LIMIT = 180.0    # seconds a test waits for a steady signal and its baseline
# Every headband session is logged whole, asked for or not, so an evening of
# visitors can be gone through the next day. An hour is about 80 MB; the
# oldest logs go once they add up to SESSION_KEEP.
SESSION_DIR = os.environ.get("SPARKLES_SESSIONS",
                             os.path.join(os.path.dirname(os.path.abspath(__file__)), "sessions"))
SESSION_KEEP = 2e9


def _prune(directory, keep):
    """Delete the oldest logs until the rest add up to no more than `keep` bytes."""
    try:
        files = sorted((os.path.join(directory, n) for n in os.listdir(directory)
                        if n.endswith(".jsonl")), key=os.path.getmtime)
    except FileNotFoundError:
        return
    total = sum(os.path.getsize(f) for f in files)
    for f in files:
        if total <= keep:
            break
        total -= os.path.getsize(f)
        os.remove(f)
        log.info("removed %s, session logs are kept under %.0f MB",
                 os.path.basename(f), keep / 1e6)


class Recording:
    """One guided test, written to disk raw enough to be scored again offline.

    The score starts over first and waits for a steady signal — against
    arrival the baseline is learned afresh too, the same way for every test
    (eyes open, sitting calmly) — then the condition runs for `secs` from the
    moment the lamps follow. Every eeg, accelerometer and ppg packet goes in as it
    arrives, and every frame with the scores the lamps used, so a new rule can
    be tried on the same minutes of somebody's head instead of a new session."""

    def __init__(self, label, secs, directory=None):
        directory = directory or RECORD_DIR
        os.makedirs(directory, exist_ok=True)
        self.name = f"{time.strftime('%Y-%m-%d_%H-%M-%S')}_{label}.jsonl"
        self.f = open(os.path.join(directory, self.name), "w")
        self.label, self.secs = label, secs
        self.t0 = time.monotonic()
        self.stage = "baseline"
        self.since = None           # when the condition began
        self.frames = []            # the condition's frames, for the summary
        self.write({"type": "meta", "label": label, "seconds": secs,
                    "started": time.strftime("%Y-%m-%dT%H:%M:%S"),
                    "settings": {k: getattr(args, k) for k in
                                 ("reference", "model", "anchor", "start", "up", "down",
                                  "calm", "range", "fit", "window", "smooth")},
                    "weights": dict(WEIGHTS),
                    "steady": {"channels": STEADY_CHANNELS, "for": STEADY_FOR,
                               "drift": STEADY_DRIFT}})

    def write(self, rec):
        rec["t"] = round(time.monotonic() - self.t0, 3)
        self.f.write(json.dumps(rec) + "\n")

    def frame(self, out):
        """Keep a frame and move the test along; the outcome once it is over."""
        now = time.monotonic()
        self.write({"type": "frame", "stage": self.stage, **out})
        if self.stage == "baseline":
            if out["phase"] == "live":
                self.stage, self.since = "condition", now
                self.write({"type": "mark", "stage": "condition"})
                log.info("%s test: under way, %.0fs of the condition now",
                         self.label, self.secs)
            elif now - self.t0 > RECORD_LIMIT:
                return "no steady signal"
        else:
            self.frames.append(out)
            if now - self.since >= self.secs:
                return "done"
        return None

    def progress(self, now):
        left = None if self.since is None else max(0.0, self.secs - (now - self.since))
        return {"label": self.label, "stage": self.stage,
                "left": None if left is None else round(left)}

    def finish(self, outcome):
        summary = self.summary(outcome)
        self.write({"type": "summary", **summary})
        self.f.close()
        log.info("%s test %s: %s", self.label, outcome, json.dumps(summary))
        return summary

    def summary(self, outcome):
        fr = self.frames
        mean = lambda xs: round(float(np.mean(xs)), 3) if xs else None
        ev = [f["evidence"] for f in fr if f.get("evidence") is not None]
        # the calm point it ended on, fitted to the visitor by then
        calm = fr[-1]["calm_point"] if fr else args.calm
        scores = {}
        for f in fr:
            for k, v in (f.get("scores") or {}).items():
                if v is not None:
                    scores.setdefault(k, []).append(v)
        return {"label": self.label, "outcome": outcome, "file": self.name,
                "seconds": round(time.monotonic() - self.since) if self.since else 0,
                "evidence": mean(ev), "calm_point": calm,
                "above_calm_point": mean([1.0 if f["evidence"] > f["calm_point"] else 0.0
                                          for f in fr if f.get("evidence") is not None]),
                "settle": ({"start": fr[0]["settle"], "end": fr[-1]["settle"],
                            "max": max(f["settle"] for f in fr)} if fr else None),
                "scores": {k: mean(v) for k, v in scores.items()},
                "bands": {b: mean([f[b] for f in fr]) for b in BANDS} if fr else {},
                "contact": mean([f["contact"] for f in fr])}


class SessionLog(Recording):
    """Every headband session, from the moment it is worn until it is off for
    good, in the guided tests' format: raw enough to be scored again offline
    with another calm point, other weights or the other way of measuring. A
    setting changed on the way is marked where it happened."""

    def __init__(self):
        _prune(SESSION_DIR, SESSION_KEEP)
        super().__init__("session", None, SESSION_DIR)
        self.stage = "session"
        self.since = self.last_frame = self.t0
        log.info("logging this session to %s", self.name)

    def frame(self, out):
        now = time.monotonic()
        self.write({"type": "frame", **out})
        self.last_frame = now
        # one a second is plenty for the summary, and an evening of them fits
        if not self.frames or now - self.frames[-1]["_at"] >= 1.0:
            self.frames.append({**out, "_at": now})

    def finish(self, outcome):
        summary = self.summary(outcome)
        self.write({"type": "summary", **summary})
        self.f.close()
        log.info("session %s after %ds, logged to %s", outcome, summary["seconds"], self.name)
        return summary


class Muse:
    def __init__(self):
        n_eeg = int(EEG_FS * max(args.window, 0.5))
        self.eeg = {ch: deque(maxlen=n_eeg) for ch in EEG_CHANS}
        self.ppg = deque(maxlen=int(PPG_FS * 8))
        self.acc_mag = deque(maxlen=int(ACC_FS * 12))
        self.settle = Settle()
        self.last_update = None
        # A healthy link delivers ~85 eeg packets/s (4 channels, 21.3 each).
        # Watching that number is how a stall shows itself before the link dies.
        self.packets = 0
        self.total_packets = 0
        self.replies = asyncio.Queue(maxsize=16)   # control replies, in arrival order
        self.pkt_mark = time.monotonic()
        self.pkt_rate = 0.0
        # Every eeg packet carries a 16-bit sequence number per channel. It is the
        # only way to tell packets lost in transit from a headband that simply
        # sends fewer, so count the gaps instead of guessing at them.
        self.last_index = {}
        self.lost = 0
        self.lost_window = 0
        self.loss = 0.0
        self.link_since = None
        self.drops = 0
        self.stability = Stability()
        self.accel = (0.0, 0.0, 1.0)
        self.battery = None
        self.bands = None                      # smoothed relative powers
        self.blink_until = 0.0
        self.blink_pending = False
        self.control_buf = ""
        self.calm_range = AutoRange()
        self.focus_range = AutoRange()
        self.started = time.monotonic()
        # seconds of data with the headband off a head; starts past the hold
        # so a headband nobody has put on yet is not worn
        self.off_for = OFF_HEAD_HOLD
        # (time, electrodes in contact, their median level) for the last few
        # seconds, to tell a steady brain signal from one still settling
        self.signal = deque()
        self.recording = None       # a guided test under way
        self.recorded = None        # the last test's summary, for the page
        self.session = None         # the log of whoever is wearing it
        self.beats = Beats()        # each heartbeat, for the flare of light on it
        self.beat_t = None
        self.ibi = None

    def _log(self, rec):
        """A raw packet or a change into the guided test and session log."""
        for r in (self.recording, self.session):
            if r:
                r.write(dict(rec))

    def end_session(self, outcome):
        if self.session:
            self.session.finish(outcome)
            self.session = None

    # notification handlers ------------------------------------------------

    def on_eeg(self, channel: str):
        buf = self.eeg[channel]

        def handler(_sender, data: bytearray):
            if len(data) < 20:
                return
            packet = bytes(data)
            index = int.from_bytes(packet[0:2], "big")
            samples = _unpack_eeg(packet)
            last = self.last_index.get(channel)
            self.last_index[channel] = index
            if last is not None:
                missed = (index - last - 1) & 0xFFFF
                if 0 < missed < 256:
                    self.lost += missed
                    self.lost_window += missed
                    # Bridge the gap rather than splice across it. Joining the
                    # packets either side makes a step, and a step reads as
                    # broadband energy — thousands of microvolts of nothing.
                    # Interpolating also keeps the time axis uniform, which the
                    # FFT assumes.
                    if buf:
                        fill = np.linspace(buf[-1], samples[0], 12 * missed + 2)[1:-1]
                        buf.extend(fill.tolist())
            self.packets += 1
            self.total_packets += 1
            buf.extend(samples)
            if self.recording or self.session:
                self._log({"type": "eeg", "ch": channel, "i": index,
                           "v": [round(v, 2) for v in samples]})
            if channel in FRONTAL:
                self._check_blink(samples)
        return handler

    def on_control(self, _sender, data: bytearray):
        """The headband answers v1/s here, as JSON split across packets: a length
        byte then that many chars. We barely care what it says — but muse-lsl
        subscribes to this and so must we, because the device hangs up when its
        replies have nowhere to go."""
        if not data:
            return
        n = data[0]
        chunk = bytes(data)[1:1 + n].decode("ascii", errors="replace")
        if chunk.startswith("{"):
            self.control_buf = ""   # a new reply; drop any fragment a lost packet orphaned
        self.control_buf += chunk
        if not self.control_buf.rstrip().endswith("}"):
            return
        msg = self.control_buf.strip()
        self.control_buf = ""
        try:
            reply = json.loads(msg)
        except ValueError:
            reply = {}
        rc = reply.get("rc")
        # its status on connect carries the battery, before telemetry has any
        if isinstance(reply.get("bp"), (int, float)):
            self.battery = float(reply["bp"])
        if rc not in (0, None):
            log.warning("headband rejected a command: %s", msg)
        elif msg == '{"rc":0}':
            log.debug("headband ack")      # keepalive acks, every 5s — noise
        else:
            log.info("headband says: %s", msg)
        try:
            self.replies.put_nowait(msg)
        except asyncio.QueueFull:
            pass    # only matters while a command is waiting, and none is

    def on_accel(self, _sender, data: bytearray):
        if len(data) < 20:
            return
        samples = _unpack_imu(bytes(data), ACCEL_SCALE)
        self.accel = samples[-1]
        for x, y, z in samples:
            self.acc_mag.append(math.sqrt(x * x + y * y + z * z))
        if self.recording or self.session:
            self._log({"type": "acc", "v": [[round(c, 4) for c in s] for s in samples]})

    def on_ppg(self, _sender, data: bytearray):
        if len(data) < 20:
            return
        samples = _unpack_ppg(bytes(data))
        self.ppg.extend(samples)
        self.beats.arrived(len(samples), time.monotonic())
        if self.recording or self.session:
            self._log({"type": "ppg", "v": samples})

    def on_telemetry(self, _sender, data: bytearray):
        if len(data) < 10:
            return
        self.battery = struct.unpack(">5H", bytes(data)[:10])[1] / 512.0

    # derived values -------------------------------------------------------

    def _check_blink(self, samples):
        now = time.monotonic()
        if now < self.blink_until:
            return
        centred = np.asarray(samples) - np.mean(samples)
        if np.abs(centred).max() > BLINK_UV:
            self.blink_until = now + BLINK_HOLD
            self.blink_pending = True

    def drop_stale_signal(self):
        """Called on reconnect. The samples either side of an outage are not
        continuous, so throw them away — but the visitor's session carries on."""
        for buf in self.eeg.values():
            buf.clear()
        self.ppg.clear()
        self.acc_mag.clear()
        # Sequence numbers restart with the link, and a rate measured across the
        # outage would average the dead time in.
        self.last_index.clear()
        self.packets = 0
        self.lost_window = 0
        self.pkt_mark = time.monotonic()
        self.signal.clear()

    def _steady(self, now) -> bool:
        """Brain activity is being measured, not the headband going on: at
        least STEADY_CHANNELS electrodes in contact for all of the last
        STEADY_FOR seconds, and their level about the same in both halves of
        it. Freshly placed electrodes start noisy and quieten over a minute or
        so as they settle onto the skin, and a baseline learned through that
        made everything afterwards look calm."""
        if not self.signal or now - self.signal[0][0] < STEADY_FOR:
            return False
        recent = [(t, n, a) for t, n, a in self.signal if now - t <= STEADY_FOR]
        if any(n < STEADY_CHANNELS or a is None for _, n, a in recent):
            return False
        half = now - STEADY_FOR / 2
        older = float(np.median([a for t, _, a in recent if t < half]))
        newer = float(np.median([a for t, _, a in recent if t >= half]))
        return 1.0 / STEADY_DRIFT <= newer / max(older, 1e-9) <= STEADY_DRIFT

    def reset_baseline(self):
        """Forget the visitor's arrival level and learn it again, link untouched.
        The score starts over with it: a baseline it was not measured against
        would make the current level meaningless."""
        log.info("reset by hand — the score starts over")
        self.settle.reset()
        self._log({"type": "reset"})

    def tune(self, name, value):
        """The lamp curve, changed under a running session from the Brain
        page. A new start level also moves the lamps there now, so it can be
        judged by eye instead of waiting out another baseline window."""
        if name in ("model", "reference"):
            if value not in (MODELS if name == "model" else REFERENCES) \
                    or value == getattr(args, name):
                return
            setattr(args, name, value)
            log.info("%s now %s", name, value)
            if name == "reference":
                # the scores mean something else now. Against arrival the
                # baseline is learned afresh; on the absolute scale the lamps
                # glide on from where they are.
                level = self.settle.level
                self.settle.reset()
                if value == "absolute":
                    self.settle.level = level
        elif name in ("start", "up", "down", "calm", "range", "fit", "pulse", "pulse_lead",
                      "waiting_glow"):
            if name in ("fit", "pulse", "pulse_lead", "waiting_glow"):
                value = max(0.0, min(1.0, value))
            setattr(args, name, value)
            log.info("%s set to %.2f", name, value)
            if name == "start" and self.settle.frozen:
                self.settle.level = value
        else:
            return
        self._log({"type": "set", name: value})

    def weigh(self, signal, value):
        """How much one signal counts, changed under a running session."""
        if signal in WEIGHTS:
            WEIGHTS[signal] = max(0.0, value)
            log.info("%s weighs %.2f", signal, WEIGHTS[signal])
            self._log({"type": "set", "weight": signal, "value": WEIGHTS[signal]})

    def record(self, label, secs):
        """A guided test: the score starts over first, the same way for every
        test, then `secs` of the condition are recorded."""
        if self.recording:
            self.recorded = self.recording.finish("replaced")
        self.recording = Recording(label, secs)
        log.info("recording a %s test to %s", label, self.recording.name)
        self.settle.reset()

    def stop_recording(self):
        if self.recording:
            self.recorded = self.recording.finish("stopped")
            self.recording = None

    def channel_noise(self):
        """Per-channel 30-45 Hz power. On a head that is jaw and temple muscle;
        an electrode in the air picks up a hundred times more, which is what
        tells it from skin when its overall level looks normal."""
        need = int(EEG_FS * args.window)
        out = {}
        for ch, buf in self.eeg.items():
            if len(buf) < need:
                out[ch] = None
                continue
            x = np.asarray(buf, dtype=float)[-need:]
            x = x - x.mean()
            spec = np.abs(np.fft.rfft(x * np.hanning(len(x)))) ** 2
            freqs = np.fft.rfftfreq(len(x), 1.0 / EEG_FS)
            mask = (freqs >= EMG_BAND[0]) & (freqs < EMG_BAND[1])
            out[ch] = float(spec[mask].mean()) if mask.any() else None
        return out

    def _emg(self, noise=None, good=None):
        """Absolute 30-45 Hz power at the temporal electrodes in contact — jaw
        and temple tension, which can hold the light back. A lifted one hisses
        like a clenched jaw and held the lamps back for nothing."""
        noise = self.channel_noise() if noise is None else noise
        vals = [noise[ch] for ch in TEMPORAL
                if noise.get(ch) is not None and (good is None or ch in good)]
        return float(np.mean(vals)) if vals else None

    def _stillness(self):
        """Spread of the accelerometer magnitude — fidgeting, shifting, looking
        around. Honest by construction: you cannot fake it while restless."""
        if len(self.acc_mag) < int(ACC_FS * 4):
            return None
        return float(np.std(np.asarray(self.acc_mag)))

    def channel_amplitude(self):
        """Per-channel peak-to-peak in microvolts, measured on 1-44Hz content.

        Raw peak-to-peak was the wrong measure: a freshly placed electrode
        drifts hundreds of microvolts below 1Hz, so a perfectly good channel
        sailed past the railed threshold and was written off as detached.
        Band-limiting drops that drift and the mains hum with it."""
        need = int(EEG_FS * args.window)
        out = {}
        for ch, buf in self.eeg.items():
            if len(buf) < need:
                out[ch] = None
                continue
            x = np.asarray(buf, dtype=float)[-need:]
            # Detrend before filtering. A 2s window only resolves 0.5Hz, so a
            # slow wander leaks straight through a 1Hz cutoff; fitting it out
            # first is what actually removes it.
            idx = np.arange(len(x))
            x = x - np.polyval(np.polyfit(idx, x, 2), idx)
            spectrum = np.fft.rfft(x)
            freqs = np.fft.rfftfreq(len(x), 1.0 / EEG_FS)
            spectrum[(freqs < 2.0) | (freqs >= 44.0)] = 0
            band = np.fft.irfft(spectrum, n=len(x))
            out[ch] = float(band.max() - band.min())
        return out

    def _contact(self, amps=None, noise=None):
        """Channels that look like skin rather than air. The level alone let a
        headband lying on the table read 4/4 on a head; the 30-45 Hz noise of
        an electrode hanging free gives it away, but only behind the ears. So a
        quiet ear electrode says the headband is on a head at all, and then
        each one counts by a looser bar: the forehead is as loud as air with
        the frontalis and reads up to 1100 uV, and the second ear can be noisy
        too. Firmly on, the tight bar for every electrode read 2/4."""
        amps = self.channel_amplitude() if amps is None else amps
        noise = {} if noise is None else noise

        def level(ch):
            a = amps.get(ch)
            return a is not None and FLAT_UV < a < (RAILED_UV if ch in TEMPORAL else FOREHEAD_UV)

        def quiet(ch, limit):
            return noise.get(ch) is None or noise[ch] < limit

        if not any(level(ch) and quiet(ch, NOISY_POWER) for ch in TEMPORAL):
            return []
        return [ch for ch in amps
                if level(ch) and (ch not in TEMPORAL or quiet(ch, 3 * NOISY_POWER))]

    def sample(self):
        """One frame of light-ready values, or None until the buffers fill."""
        need = int(EEG_FS * args.window)
        ready = [ch for ch, buf in self.eeg.items() if len(buf) >= need]
        if not ready:
            return None

        amps = self.channel_amplitude()
        noise = self.channel_noise()
        good = set(self._contact(amps, noise))
        still = self._stillness()
        pulse = _pulse_clarity(self.ppg) if args.ppg else None
        if not _alive(still, pulse):
            good = set()            # a table, however its electrodes read
        use = [ch for ch in ready if ch in good] or ready   # fall back rather than stall

        totals = {b: 0.0 for b in BANDS}
        for ch in use:
            x = np.asarray(self.eeg[ch], dtype=float)[-need:]
            for band, power in _band_powers(x).items():
                totals[band] += power

        overall = sum(totals.values())
        if overall <= 0:
            return None
        rel = {b: totals[b] / overall for b in BANDS}

        if self.bands is None:                              # EMA to stop the flicker
            self.bands = rel
        else:
            a = args.smooth
            self.bands = {b: a * rel[b] + (1 - a) * self.bands[b] for b in BANDS}
        rel = self.bands

        calm = rel["alpha"] / (rel["alpha"] + rel["beta"] + 1e-9)
        focus = rel["beta"] / (rel["alpha"] + rel["theta"] + 1e-9)

        ax, ay, az = self.accel
        mag = math.sqrt(ax * ax + ay * ay + az * az)
        motion = min(1.0, abs(mag - 1.0) * 5.0)
        pitch = math.degrees(math.atan2(-ax, math.sqrt(ay * ay + az * az) + 1e-9))
        roll = math.degrees(math.atan2(ay, az if abs(az) > 1e-9 else 1e-9))

        blink = self.blink_pending
        self.blink_pending = False

        bpm = None
        if args.ppg and len(self.ppg) >= int(PPG_FS * 6):
            ppg = np.asarray(self.ppg)
            bpm = _heart_rate(ppg)
            beat = self.beats.update(ppg, bpm)
            if beat:
                self.beat_t, self.ibi = beat
                if self.recording or self.session:
                    self._log({"type": "beat", "t": round(beat[0], 3), "ibi": round(beat[1], 3)})

        now = time.monotonic()
        dt = 0.0 if self.last_update is None else min(now - self.last_update, 1.0)
        self.last_update = now

        elapsed = now - self.pkt_mark
        if elapsed >= 1.0:
            self.pkt_rate = self.packets / elapsed
            expected = self.packets + self.lost_window
            self.loss = self.lost_window / expected if expected else 0.0
            self.packets = 0
            self.lost_window = 0
            self.pkt_mark = now

        on_head = len(good) >= SETTLE_CONTACT
        if on_head:
            self.off_for = 0.0
        else:
            # counted in frames, not wall time, so a reconnect's dead air is
            # not taken for the headband lying on a table
            self.off_for += dt
        worn = self.off_for < OFF_HEAD_HOLD

        levels = [amps[c] for c in good]
        self.signal.append((now, len(good), float(np.median(levels)) if levels else None))
        while self.signal and now - self.signal[0][0] > STEADY_FOR + 1.0:
            self.signal.popleft()

        emg = self._emg(noise, good)
        st = self.settle.update(now, dt, on_head, {
            "alpha": rel["alpha"],
            "beta":  rel["beta"],
            "theta": rel["theta"],
            "still": still,
            "emg":   emg,
            "bpm":   bpm,
        }, steady=self._steady(now))

        out = {
            "t": round(now - self.started, 2),
            "settle": round(st["settle"], 4),
            "session": round(st["session"], 1),
            "phase": st["phase"],
            **{b: round(rel[b], 4) for b in BANDS},
            "calm": round(self.calm_range(calm), 4),
            "focus": round(self.focus_range(focus), 4),
            "motion": round(motion, 4),
            "pitch": round(pitch, 1),
            "roll": round(roll, 1),
            "blink": blink,
            "contact": len(good),
            "pulse": None if pulse is None else round(pulse, 1),
            "good": sorted(good),
            "noise": {ch: (None if v is None else float(f"{v:.3g}"))
                      for ch, v in noise.items()},
            "worn": worn,
            "pps": round(self.pkt_rate, 1),
            "loss": round(self.loss, 3),
            "lost": self.lost,
            "link": round(now - self.link_since, 1) if self.link_since else 0.0,
            "drops": self.drops,
            "channels": {ch: (None if a is None else round(a, 1))
                         for ch, a in amps.items()},
            "evidence": (None if st.get("evidence") is None
                         else round(st["evidence"], 3)),
            "calm_point": round(self.settle.calm_point(), 3),
            # where the lamps stand against the calm point, for their colour
            "tone": round(_tone(st["settle"]), 3),
            "scores": st.get("scores", {}),
            # the last heartbeat, on the clock the bridge shares, and the
            # interval the next is expected at; the flare itself is the bridge's
            "beat_t": None if self.beat_t is None else round(self.beat_t, 3),
            "ibi": None if self.ibi is None else round(self.ibi, 3),
            "pulse": args.pulse,
            "pulse_lead": args.pulse_lead,
            "waiting_glow": args.waiting_glow,
        }
        if bpm:
            out["bpm"] = round(bpm, 1)
        if self.battery is not None:
            out["battery"] = round(self.battery, 1)
        # the body's raw values, as the scores saw them, for scoring again offline
        out["still"] = None if still is None else round(still, 5)
        out["emg"] = None if emg is None else float(f"{emg:.3g}")

        # every session is logged, from the headband going on until it has been
        # off for SESSION_DROP or the link gone for longer than LINK_GRACE
        if self.session and self.off_for > SESSION_DROP:
            self.end_session("taken off")
        elif self.session and now - self.session.last_frame > LINK_GRACE:
            self.end_session("link lost")
        if self.session is None and worn:
            self.session = SessionLog()
        if self.session:
            self.session.frame(out)

        if self.recording:
            outcome = self.recording.frame(out)
            if outcome:
                self.recorded = self.recording.finish(outcome)
                self.recording = None
            else:
                out["recording"] = self.recording.progress(now)
        if self.recorded:
            out["recorded"] = self.recorded
        return out


def _bar(value: float, width=24) -> str:
    filled = int(round(min(1.0, max(0.0, value)) * width))
    return "█" * filled + "░" * (width - filled)


class Meters:
    """Redraws a fixed block of lines in place."""

    def __init__(self):
        self.lines = 0

    def draw(self, s: dict):
        phase = {"waiting": "no headband",
                 "anchor": f"learning baseline, {max(0, args.anchor - s['session']):.0f}s left",
                 "live": f"session {s['session']:.0f}s"}[s["phase"]]
        rows = [
            f"Muse 2  ·  battery {s.get('battery', '--')}%  ·  "
            f"contact {s['contact']}/4  ·  {phase}",
            "",
            f"  {'SETTLE':<6} {_bar(s['settle'])}  {s['settle']:.2f}",
            "",
        ]
        for band in BANDS:
            rows.append(f"  {band:<6} {_bar(s[band] * 2.5)}  {s[band]:.2f}")
        rows.append("")
        rows.append(f"  {'calm':<6} {_bar(s['calm'])}  {s['calm']:.2f}")
        rows.append(f"  {'focus':<6} {_bar(s['focus'])}  {s['focus']:.2f}")
        rows.append(f"  {'motion':<6} {_bar(s['motion'])}  {s['motion']:.2f}"
                    f"   pitch {s['pitch']:>6.1f}°  roll {s['roll']:>6.1f}°")
        bpm = f"{s['bpm']:.0f}" if "bpm" in s else "--"
        rows.append(f"  {'bpm':<6} {bpm:<6}  blink {'●' if s['blink'] else '·'}")
        rows.append("")
        fit = []
        for ch, a in s.get("channels", {}).items():
            mark = "·" if a is None else ("ok" if FLAT_UV < a < RAILED_UV else "--")
            fit.append(f"{ch} {'?' if a is None else f'{a:.0f}'}µV {mark}")
        rows.append("  " + "   ".join(fit))

        if self.lines:
            sys.stdout.write(f"\033[{self.lines}A")
        sys.stdout.write("".join(f"\033[2K{r}\n" for r in rows))
        sys.stdout.flush()
        self.lines = len(rows)


adapter = None          # the radio in use, chosen by _choose_adapter
SYS_BLUETOOTH = "/sys/class/bluetooth"


def _blocked(path):
    """rfkill on: a radio that is there but switched off, as a new one was."""
    for kill in glob.glob(os.path.join(path, "rfkill*")):
        for flag in ("soft", "hard"):
            try:
                if open(os.path.join(kill, flag)).read().strip() == "1":
                    return True
            except OSError:
                pass
    return False


def _choose_adapter():
    """A USB Bluetooth adapter whenever one is plugged in and not blocked,
    the built-in radio only without. Left to bleak, which takes the first
    powered one it lists, the headband went to the weak built-in radio as
    often as to the dongle. Chosen again before every scan, so plugging the
    dongle in or pulling it out takes effect at the next connect."""
    global adapter
    pick = args.adapter
    if pick == "auto":
        usb, other = [], []
        for path in sorted(glob.glob(os.path.join(SYS_BLUETOOTH, "hci*"))):
            name = os.path.basename(path)
            if ":" in name or _blocked(path):
                continue            # hciN:M are connections, not radios
            dev = os.path.realpath(os.path.join(path, "device"))
            (usb if "/usb" in dev else other).append(name)
        pick = (usb + other or [None])[0]
        kind = "USB dongle" if pick in usb else "built-in"
    else:
        kind = "as asked"
    if pick != adapter:
        log.info("using Bluetooth adapter %s (%s)", pick or "bleak's default", kind)
        adapter = pick
    return pick


def _bluez():
    return {"adapter": adapter} if adapter else {}


def _controller_address():
    """bluetoothctl knows controllers by address, not by hciN."""
    if not adapter or not shutil.which("hcitool"):
        return None
    try:
        out = subprocess.run(["hcitool", "dev"], capture_output=True, text=True,
                             timeout=3).stdout
    except Exception:
        return None
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0] == adapter:
            return parts[1]
    return None


async def _bluetoothctl(*commands, wait=5.0):
    """Commands piped into bluetoothctl, aimed at the radio in use: its command
    line cannot pick a controller, but select on its input can."""
    ctrl = _controller_address()
    script = "".join(f"{c}\n" for c in ([f"select {ctrl}"] if ctrl else []) + list(commands))
    proc = await asyncio.create_subprocess_exec(
        BLUETOOTHCTL, stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.DEVNULL)
    out, _ = await asyncio.wait_for(proc.communicate(script.encode()), wait)
    return out.decode(errors="replace")


async def scan_report(timeout: float = 5.0):
    _choose_adapter()
    """Every Muse in range, with signal strength. RSSI is the point: the drops
    look like a marginal link, and a number beats guessing. Roughly, -60 is
    comfortable, -80 is where a steady EEG stream starts to struggle."""
    found = await BleakScanner.discover(timeout=timeout, return_adv=True, bluez=_bluez())
    out = []
    for device, adv in found.values():
        if device.name and device.name.lower().startswith("muse"):
            out.append({"address": device.address, "name": device.name,
                        "rssi": getattr(adv, "rssi", None)})
    return sorted(out, key=lambda d: d["rssi"] if d["rssi"] is not None else -999,
                  reverse=True)


def _session_lock():
    """One muse session at a time.

    The headband takes a single connection, so two sessions fight over it and
    both measurements come out wrong — which has happened twice. The OS drops a
    flock however the process dies, SIGKILL included, so a crash can never
    leave it stuck. Holding it is also what makes _release_stale_link safe:
    while we have the lock, no other session can own a Muse link."""
    f = open(LOCK_PATH, "a+")
    deadline = time.monotonic() + LOCK_WAIT
    while True:
        try:
            fcntl.flock(f, fcntl.LOCK_EX | fcntl.LOCK_NB)
            break
        except OSError:
            if time.monotonic() > deadline:
                f.seek(0)
                holder = f.read().strip() or "?"
                f.close()
                return None, holder
            time.sleep(0.5)
    f.seek(0)
    f.truncate()
    f.write(str(os.getpid()))
    f.flush()
    return f, None


async def _release_stale_link():
    """Disconnect any Muse BlueZ is still holding from a run that died.

    BlueZ owns the connection, not the process that asked for it, so a session
    killed without its teardown leaves the headband connected to nobody. A
    connected Muse stops advertising, so every scan after that comes up empty —
    the "waiting for the headband" after a Stop. Called between links, while
    we hold the session lock, so any Muse connected now cannot be ours."""
    if not shutil.which(BLUETOOTHCTL):
        return
    try:
        out = await _bluetoothctl("devices Connected")
    except Exception:
        return
    for line in out.splitlines():
        parts = re.sub(r"\x1b\[[0-9;]*m", "", line).split(None, 2)
        if len(parts) == 3 and parts[0] == "Device" and parts[2].lower().startswith("muse"):
            log.warning("BlueZ is still holding %s from a run that did not tear "
                        "down — releasing it", parts[2])
            try:
                await _bluetoothctl(f"disconnect {parts[1]}", wait=10.0)
            except Exception:
                pass


async def find_muse(address: str = None):
    """Returns BLEDevice objects, never bare addresses.

    Handing BleakClient an address string makes the BlueZ backend go and resolve
    it to a dbus path of its own accord, and the Muse only advertises in bursts —
    by the time it looks, the cache has gone cold and you get "Device with
    address ... was not found" despite the scan having just seen it."""
    log.debug("scanning for a Muse…")
    if address:
        device = await BleakScanner.find_device_by_address(address, timeout=8.0,
                                                            bluez=_bluez())
        return [device] if device else []
    devices = await BleakScanner.discover(timeout=8.0, bluez=_bluez())
    return [d for d in devices if d.name and d.name.lower().startswith("muse")]


async def _keepalive(client):
    """Poke the control characteristic periodically. Streaming notifications on
    their own do not count as activity — the headband hangs up on a control
    channel that has gone quiet, which reads as random disconnects."""
    while True:
        await asyncio.sleep(KEEPALIVE)
        try:
            await client.write_gatt_char(CONTROL, _cmd("k"), response=False)
        except Exception:
            return          # link is already gone; the session loop handles it


async def _first_data_watch(muse, since):
    """Say plainly whether the stream ever started. Accepting the commands and
    then sending nothing looks identical to a healthy connection otherwise.

    Counts from this session's starting point: the total is cumulative, and
    checking it raw let a previous session's packets pass for this one's."""
    start = muse.total_packets
    for _ in range(100):
        await asyncio.sleep(0.1)
        if muse.total_packets > start:
            log.info("first eeg packet %.1fs after start", time.monotonic() - since)
            return
    log.warning("no eeg packets 10s after start — the headband took the "
                "commands but is not streaming")


async def _command(client, muse, text, expect=None, timeout=2.0):
    """Send one control command and wait for its own reply.

    The headband acks every command, but the acks lag. Waiting on 'any reply
    since I cleared' let the late ack to the preset satisfy the wait for 's',
    so 'd' went out two seconds before the headband had answered the status
    request — and that session connected, reported streaming, and sent nothing.
    Drain whatever is queued, send, then wait for a reply that matches."""
    while not muse.replies.empty():
        muse.replies.get_nowait()
    await client.write_gatt_char(CONTROL, _cmd(text), response=False)
    deadline = time.monotonic() + timeout
    while True:
        left = deadline - time.monotonic()
        try:
            if left <= 0:
                raise asyncio.TimeoutError
            msg = await asyncio.wait_for(muse.replies.get(), timeout=left)
        except asyncio.TimeoutError:
            log.warning("no reply to %r within %.0fs", text, timeout)
            return None
        if expect is None or expect(msg):
            return msg


async def _teardown(client, halt=True):
    """Best effort and bounded — a link that is already gone must not hang us."""
    if halt:
        try:
            await asyncio.wait_for(
                client.write_gatt_char(CONTROL, _cmd("h"), response=False), 3.0)
        except Exception:
            pass
    try:
        await asyncio.wait_for(client.disconnect(), 5.0)
    except Exception:
        pass


async def _subscribe_and_start(client, muse):
    # Control first, like muse-lsl: the replies to v1/s start coming back
    # as soon as they are asked for.
    await client.start_notify(CONTROL, muse.on_control)
    for ch, uuid in EEG_CHANS.items():
        await client.start_notify(uuid, muse.on_eeg(ch))
    await client.start_notify(ACCEL, muse.on_accel)
    await client.start_notify(TELEMETRY, muse.on_telemetry)
    if args.ppg:
        await client.start_notify(PPG_IR, muse.on_ppg)

    # One command at a time, each waiting for its own reply, so 'd' can only
    # go out once the headband has actually answered 's'.
    await _command(client, muse, "v1", expect=lambda m: '"fw"' in m)
    await _command(client, muse, PRESET)
    status = await _command(client, muse, "s",
                            expect=lambda m: '"hn"' in m or '"sn"' in m, timeout=3.0)
    if status is None:
        log.warning("no status reply — starting anyway, but it may not stream")
    await _command(client, muse, "d")


async def run_session(device, muse):
    dropped = asyncio.Event()
    started = time.monotonic()
    muse.drop_stale_signal()

    client = BleakClient(device, disconnected_callback=lambda _c: dropped.set(),
                         bluez=_bluez(),
                         timeout=CONNECT_TIMEOUT)
    # Every step is bounded. BlueZ will happily block forever on a stale link,
    # and hanging with nothing in the log is the worst way for this to fail —
    # far better to give up, say so, and scan again.
    log.info("connecting to %s…", device.address)
    muse.stability.attempt()
    try:
        await asyncio.wait_for(client.connect(), timeout=CONNECT_TIMEOUT)
    except BaseException as e:
        if not isinstance(e, asyncio.CancelledError):
            muse.stability.failed("connect", e)
        # The cleanup below only covered links that finished connecting. A
        # connect that failed or timed out mid-flight can leave BlueZ holding a
        # half-open link, and every later attempt then wedges against it — the
        # stale link that took bluetoothctl to clear by hand. Always tear down.
        await _teardown(client, halt=False)
        raise
    log.info("connected to %s", device.address)
    muse.link_since = time.monotonic()
    if muse.recording:
        muse.recording.write({"type": "link", "up": True})
    muse.stability.connected()

    alive = None
    watch = None
    phase = "setup"
    try:
        await asyncio.wait_for(_subscribe_and_start(client, muse), timeout=SETUP_TIMEOUT)
        phase = "streaming"
        log.info("streaming (preset %s) — ctrl-c to stop", PRESET)

        meters = None if args.json else Meters()
        period = 1.0 / args.rate
        next_at = time.monotonic()
        alive = asyncio.create_task(_keepalive(client))
        watch = asyncio.create_task(_first_data_watch(muse, time.monotonic()))
        logged = time.monotonic()
        while not dropped.is_set():
            next_at += period
            await asyncio.sleep(max(0.0, next_at - time.monotonic()))
            s = muse.sample()
            if s is None:
                continue
            if meters:
                meters.draw(s)
            else:
                writer.write(json.dumps(s) + "\n")
            # only while worn: a headband left switched on would otherwise
            # fill the log with empty lines all day
            if s["worn"] and time.monotonic() - logged >= SCORE_LOG:
                logged = time.monotonic()
                ev = "--" if s["evidence"] is None else f"{s['evidence']:.2f}"
                # each electrode's level in uV and 30-45 Hz noise, to tune the
                # steady and in-the-air rules against real heads
                noise = s["noise"]
                uv = " ".join(
                    f"{c} {'?' if a is None else round(a)}/"
                    f"{'?' if noise.get(c) is None else format(noise[c], '.0e')}"
                    for c, a in s["channels"].items())
                log.info("%s  settle %.2f  evidence %s  contact %d/4 (%s uV/noise)  "
                         "pulse %s  %s", s["phase"], s["settle"], ev, s["contact"], uv,
                         s["pulse"], muse.settle.describe())
    except asyncio.CancelledError:
        raise
    except Exception as e:
        muse.stability.failed(phase, e)
        raise
    finally:
        for task in (alive, watch):
            if task:
                task.cancel()
        await _teardown(client)
        muse.stability.disconnected(dropped=dropped.is_set())
        if muse.recording:
            muse.recording.write({"type": "link", "up": False})

    lasted = time.monotonic() - muse.link_since
    muse.link_since = None
    muse.drops += 1
    log.warning("headband disconnected after %.1fs (drop #%d this run)",
                time.monotonic() - started, muse.drops)
    return lasted


def _read_commands(loop, muse, stream):
    """One command per line on stdin: the Brain page sends them down the pipe
    main.py holds, and by hand you can type them. Read on a thread, applied on
    the loop that owns the score."""
    for line in stream:
        words = line.split()
        if words == ["reset"]:
            call = (muse.reset_baseline,)
        elif len(words) == 3 and words[:2] in (["set", "model"], ["set", "reference"]):
            call = (muse.tune, words[1], words[2])
        elif len(words) == 3 and words[0] == "set":
            try:
                call = (muse.tune, words[1], float(words[2]))
            except ValueError:
                continue
        elif len(words) == 4 and words[:2] == ["set", "weight"]:
            try:
                call = (muse.weigh, words[2], float(words[3]))
            except ValueError:
                continue
        elif words == ["record", "stop"]:
            call = (muse.stop_recording,)
        elif (len(words) == 3 and words[0] == "record"
              and re.fullmatch(r"[a-z_-]{1,20}", words[1])):
            try:
                call = (muse.record, words[1], float(words[2]))
            except ValueError:
                continue
        else:
            continue
        try:
            loop.call_soon_threadsafe(*call)
        except RuntimeError:
            return          # loop already closed, we are shutting down


async def main():
    global writer
    writer = FrameWriter()
    if args.scan:
        devices = await scan_report()
        if args.json:
            print(json.dumps(devices), flush=True)
        else:
            for d in devices:
                print(f"{d['address']}  {d['name']}  {d['rssi']} dBm")
        return

    lock, holder = _session_lock()
    if lock is None:
        log.error("another muse session is already running (pid %s) — stop it "
                  "first; two sessions fight over a headband that takes one "
                  "connection", holder)
        raise SystemExit(1)

    # Stop cleanly on SIGTERM, which is what the Brain page's Stop and the
    # service's restart sweep both send, and on SIGINT even when it arrives
    # ignored — a background job inherits SIGINT as ignored, and Python keeps
    # it that way. Without this both skip the teardown: no halt, no disconnect,
    # and BlueZ goes on holding a link nobody is reading.
    main_task = asyncio.current_task()
    loop = asyncio.get_running_loop()
    for sig in (signal.SIGTERM, signal.SIGINT):
        try:
            loop.add_signal_handler(sig, main_task.cancel)
        except (NotImplementedError, RuntimeError):
            pass

    # One Muse for the whole run. A reconnect must not wipe the visitor's
    # baselines — losing the link for three seconds is not a new person, and
    # rebuilding this per session meant the anchor window could never finish.
    muse = Muse()
    threading.Thread(target=_read_commands, args=(loop, muse, sys.stdin),
                     daemon=True, name="commands").start()
    asyncio.create_task(_loop_lag_watch(muse.stability))
    asyncio.create_task(_stability_report(muse.stability))
    try:
        if args.soak:
            log.info("soak test: %.0f min, then a stability summary", args.soak)
            try:
                await asyncio.wait_for(_run(muse), timeout=args.soak * 60)
            except asyncio.TimeoutError:
                pass
        else:
            await _run(muse)
    except asyncio.CancelledError:
        log.info("stopping — link torn down")
    finally:
        muse.stop_recording()       # a test cut short still leaves its file whole
        muse.end_session("stopped")
        muse.stability.summary()
        lock.close()


async def _connect_racing(device, muse):
    """BlueZ races itself on connect. When the headband's ATT channel comes up
    before the kernel reports the link, it decides the device is 'already
    connected', drops its own setup, and the connect fails about 3 s in with
    'failed to discover services'. Which side wins is luck — five losses in a
    row have been seen — so retry those at once with the device in hand rather
    than paying a wait and a full rescan for each."""
    for attempt in range(QUICK_RETRIES):
        try:
            return await run_session(device, muse)
        except Exception as e:
            if not any(m in str(e) for m in RACE_ERRORS) or attempt == QUICK_RETRIES - 1:
                raise
            log.info("lost BlueZ's connect race — trying again at once")
            await asyncio.sleep(0.5)


async def _run(muse):
    # Scanning with the headband switched off is the normal state now, so say
    # it once when it goes rather than on every scan all day.
    missing = False
    device = None       # the headband in hand, kept across a glitch in the link
    while True:
        try:
            if device is None:
                _choose_adapter()
                await _release_stale_link()
                found = await find_muse(args.address)
                if not found:
                    if not missing:
                        log.info("no Muse in range — scanning until one is switched "
                                 "on (and out of the phone app)")
                        missing = True
                    await asyncio.sleep(RETRY_DELAY)
                    continue
                missing = False
                device = found[0]
                log.info("found %s (%s)", device.name, device.address)
            lasted = await _connect_racing(device, muse)
            # A link that had been working went quiet: a glitch, not someone
            # leaving, and the headband is advertising again at once. Straight
            # back to it, no wait and no 8 s scan, while the lamps hold. If it
            # was switched off after all, the connect times out and we scan.
            if lasted is not None and lasted >= GLITCH_AFTER and not args.no_reconnect:
                log.info("reconnecting to %s straight away", device.address)
                continue
            device = None
        except asyncio.CancelledError:
            raise
        except Exception as e:
            log.error("session failed: %s", e)
            device = None
        if args.no_reconnect:
            return
        await asyncio.sleep(RETRY_DELAY)


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        print()
