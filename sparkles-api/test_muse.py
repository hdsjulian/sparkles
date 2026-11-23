#!/usr/bin/env python3
"""
Tests for the Muse headband pipeline — muse.py and muse_bridge.py.

No hardware needed: the BLE side runs against a fake BleakClient that
misbehaves the way the real headband did — late acks, connects that fail or
hang, dropped packets, a sparkles restart under the bridge. Each of those
was a real bug; these are here so they stay fixed.

Usage:
    python3 test_muse.py
"""

import asyncio
import io
import json
import math
import os
import queue
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

# session logs from every test here, and from the muse.py runs they spawn,
# stay out of the real folder
os.environ["SPARKLES_SESSIONS"] = tempfile.mkdtemp()

# both scripts parse argv at import
sys.argv = ["muse.py", "--json", "--preset", "p21"]
import muse  # noqa: E402
SOCK = "/tmp/sparkles_test_music.sock"
sys.argv = ["muse_bridge.py", "--sock", SOCK]
import muse_bridge  # noqa: E402

G, R, X = "\033[32m", "\033[31m", "\033[0m"
failures = []


def check(name, cond, detail=""):
    print(f"  {G}✓{X} {name}" if cond else f"  {R}✗{X} {name}  {detail}")
    if not cond:
        failures.append(name)


def decode():
    print("decode")
    vals = [0, 2048, 4095, 1024, 3072, 100, 200, 300, 400, 500, 600, 700]
    bits = 0
    for v in vals:
        bits = (bits << 12) | v
    got = muse._unpack_eeg((7).to_bytes(2, "big") + bits.to_bytes(18, "big"))
    check("12-bit eeg samples", all(abs(g - (v - 2048) * muse.EEG_LSB) < 1e-9
                                    for g, v in zip(got, vals)))
    check("control frames", muse._cmd("d") == b"\x02d\n")


def settle():
    print("settle scoring against arrival, building up")
    # what these were written for: the arrival baseline, a 0.6 bar to rise,
    # and the Brain waves preset
    saved_settings = (muse.args.reference, muse.args.calm, muse.args.range, muse.args.model)
    saved_preset = dict(muse.WEIGHTS)
    muse.args.reference, muse.args.calm, muse.args.model = "arrival", 0.6, "build"
    muse.WEIGHTS.update(alpha=2, beta=2, theta=0, bpm=0.5, still=0.25, emg=0.25)
    import random
    rng = random.Random(0)
    n = lambda v, p: v * (1 + rng.uniform(-p, p))
    calm_brain = lambda: {"alpha": n(0.34, .10), "beta": n(0.20, .10), "theta": n(0.20, .10)}
    arrival_brain = lambda: {"alpha": n(0.20, .10), "beta": n(0.30, .10), "theta": n(0.20, .10)}
    arrival = lambda: {**arrival_brain(), "still": n(0.010, .15),
                       "emg": n(100.0, .15), "bpm": n(74.0, .04)}
    relaxed = lambda: {**calm_brain(), "still": n(0.003, .15),
                       "emg": n(30.0, .15), "bpm": n(63.0, .04)}
    # a game: sitting stiller and looser-jawed than on arrival, mind working
    gaming = lambda: {"alpha": n(0.12, .10), "beta": n(0.40, .10), "theta": n(0.20, .10),
                      "still": n(0.003, .15), "emg": n(30.0, .15), "bpm": n(74.0, .04)}
    body_only = lambda: {**relaxed(), **arrival_brain()}
    fidgeting = lambda: {**calm_brain(), "still": n(0.030, .15),
                         "emg": n(300.0, .15), "bpm": n(84.0, .04)}

    def run(frames, secs):
        s, t = muse.Settle(), 0.0
        for _ in range(int(muse.args.anchor / 0.1)):
            t += 0.1
            s.update(t, 0.1, True, arrival())
        out = None
        for _ in range(int(secs / 0.1)):
            t += 0.1
            out = s.update(t, 0.1, True, frames())
        return out

    check("genuine settling lights up", run(relaxed, 150)["settle"] > 0.8)
    check("sitting still while concentrating does not", run(gaming, 180)["settle"] < 0.15)
    check("nor does a calm body on its own", run(body_only, 180)["settle"] < 0.15)
    check("calm brain waves in a fidgeting body are held back",
          run(fidgeting, 180)["settle"] < 0.15)
    check("staying as you arrived earns nothing", run(arrival, 180)["settle"] < 0.15)

    # the weights decide what counts: weighted to the body alone, a calm body
    # does light the room
    saved_weights = dict(muse.WEIGHTS)
    muse.WEIGHTS.update(alpha=0, beta=0, theta=0, bpm=2, still=1, emg=2)
    try:
        check("weighted to the body, a calm body lights it", run(body_only, 150)["settle"] > 0.8)
    finally:
        muse.WEIGHTS.clear()
        muse.WEIGHTS.update(saved_weights)

    def anchored():
        s, t, half = muse.Settle(), 0.0, None
        for i in range(int(muse.args.anchor / 0.1) + 5):
            t += 0.1
            out = s.update(t, 0.1, True, arrival())
            if i == int(muse.args.anchor / 0.2):
                half = out["settle"]
        return s, t, half, out["settle"]

    # a session comes up to its starting level while the baseline is learned
    s, t, half, level = anchored()
    check("the lamps come up while the baseline is learned",
          abs(half - muse.args.start / 2) < 0.02, f"{half:.3f} halfway through")
    check("and a session starts at the chosen level",
          abs(level - muse.args.start) < 0.01, f"{level:.3f}")

    # from there the climb is quick at first, flattening toward full, read
    # every 10 s of steady calm
    levels = [level]
    for _ in range(4):
        for _ in range(100):
            t += 0.1
            out = s.update(t, 0.1, True, relaxed())
        levels.append(out["settle"])
    gains = [b - a for a, b in zip(levels, levels[1:])]
    check("the climb is quick at first and flattens toward full",
          all(a > b > 0 for a, b in zip(gains, gains[1:])) and levels[-1] < 1.0,
          [round(v, 3) for v in levels])

    # and getting tenser than you arrived dims it from the start
    tense = lambda: {"alpha": n(0.12, .10), "beta": n(0.40, .10), "theta": n(0.20, .10),
                     "still": n(0.030, .15), "emg": n(300.0, .15), "bpm": n(84.0, .04)}
    s, t, _, level = anchored()
    for _ in range(100):
        t += 0.1
        out = s.update(t, 0.1, True, tense())
    check("getting tenser than you arrived dims the lamps", out["settle"] < 0.6 * level,
          f"{level:.2f} -> {out['settle']:.2f} in 10 s")

    print("settle scoring against arrival, following calm")
    muse.args.model, muse.args.calm, muse.args.range = "follow", 0.5, 0.3
    s, t, _, level = anchored()
    levels = []
    for _ in range(18):
        for _ in range(10):
            t += 0.1
            out = s.update(t, 0.1, True, relaxed())
        levels.append(out["settle"])
        for _ in range(90):
            t += 0.1
            out = s.update(t, 0.1, True, relaxed())
    check("settling glides the lamps up rather than jumping",
          level < levels[0] < level + 0.1, f"{level:.2f} -> {levels[0]:.2f} in 1 s")
    check("genuine settling lights them most of the way", levels[5] > 0.7, f"{levels[5]:.2f}")
    check("and a given calm holds a given brightness, however long",
          abs(levels[-1] - levels[5]) < 0.03, f"{levels[5]:.2f} then {levels[-1]:.2f}")
    held = run(arrival, 180)["settle"]
    check("staying as you arrived holds the brightness at the calm point",
          abs(held - muse.args.start) < 0.06, f"{held:.2f}")
    check("concentrating dims them a little", run(gaming, 60)["settle"] < muse.args.start - 0.05)
    check("tensing up takes them toward the faint glow", run(tense, 60)["settle"] < 0.15)

    # a dropped link takes 16-19s to come back, and that is not a new visitor
    s, t = muse.Settle(), 0.0
    for _ in range(int(muse.args.anchor / 0.1) + 5):
        t += 0.1
        s.update(t, 0.1, True, arrival())
    t += 20.0
    out = s.update(t, 0.1, True, arrival())
    check("a reconnect keeps the visitor", out["phase"] == "live", out["phase"])
    t += muse.LINK_GRACE + 1
    out = s.update(t, 0.1, True, arrival())
    check("a long outage starts a new visitor", out["phase"] == "anchor", out["phase"])

    muse.args.reference, muse.args.calm, muse.args.range, muse.args.model = saved_settings
    muse.WEIGHTS.clear()
    muse.WEIGHTS.update(saved_preset)


def absolute():
    print("settle scoring on one scale for everybody")
    import random
    rng = random.Random(1)
    n = lambda v, p: v * (1 + rng.uniform(-p, p))
    # someone sitting quietly at a desk, as muse.ABSOLUTE has them
    seated = lambda: {"alpha": n(0.27, .1), "beta": n(0.15, .1), "theta": n(0.55, .1),
                      "still": n(0.005, .15), "emg": n(2e4, .15), "bpm": n(66.0, .03)}
    # eyes closed, slack jaw, slow heart: alpha's share up by two thirds
    relaxed = lambda: {"alpha": n(0.45, .1), "beta": n(0.10, .1), "theta": n(0.45, .1),
                       "still": n(0.0025, .15), "emg": n(1e4, .15), "bpm": n(60.0, .03)}
    # jumping and shouting: a shaking accelerometer, a loud jaw, a racing heart
    wild = lambda: {"alpha": n(0.15, .1), "beta": n(0.30, .1), "theta": n(0.55, .1),
                    "still": n(0.08, .15), "emg": n(5e5, .15), "bpm": n(95.0, .03)}

    def run(frames, secs, s=None, t=0.0):
        s = s or muse.Settle()
        out = None
        for _ in range(max(1, int(secs / 0.1))):
            t += 0.1
            out = s.update(t, 0.1, True, frames())
        return s, t, out

    _, _, out = run(seated, 0.1)
    check("nothing to learn first: the lamps follow from the first steady frame",
          out["phase"] == "live", out["phase"])
    _, _, out = run(seated, 120)
    check("sitting quietly is the calm point", abs(out["evidence"] - muse.args.calm) < 0.06,
          f"{out['evidence']:.2f}")
    check("and holds the brightness there", abs(out["settle"] - muse.args.start) < 0.06,
          f"{out['settle']:.2f}")
    s, t, out = run(relaxed, 60)
    check("a visitor who sits down calm lights the lamps", out["settle"] > 0.7,
          f"{out['settle']:.2f}")
    bright = out["settle"]
    s, t, out = run(wild, 5, s, t)
    check("jumping or shouting dims them within seconds", out["settle"] < 0.6 * bright,
          f"{bright:.2f} -> {out['settle']:.2f} in 5 s")
    s, t, out = run(wild, 25, s, t)
    check("down to the faint glow", out["settle"] < 0.05, f"{out['settle']:.2f}")
    check("the tone is -1 at the faint glow, 0 at the calm point, 1 at full",
          muse._tone(0.0) == -1.0 and muse._tone(muse.args.start) == 0.0
          and muse._tone(1.0) == 1.0, [muse._tone(v) for v in (0.0, muse.args.start, 1.0)])



def fit():
    print("each visitor's calm point fitted to them")
    import random
    rng = random.Random(2)
    n = lambda v, p: v * (1 + rng.uniform(-p, p))
    # sitting quietly, but with a tense jaw and a nervous heart, as the
    # visitors who could not light the room were
    tense = lambda: {"alpha": n(0.20, .1), "beta": n(0.15, .1), "theta": n(0.6, .1),
                     "still": n(0.005, .15), "emg": n(2e5, .15), "bpm": n(85.0, .03)}
    relaxed = lambda: {"alpha": n(0.45, .1), "beta": n(0.10, .1), "theta": n(0.45, .1),
                       "still": n(0.0025, .15), "emg": n(1e4, .15), "bpm": n(60.0, .03)}

    def run(frames, secs, s=None, t=0.0):
        s = s or muse.Settle()
        out = None
        for _ in range(max(1, int(secs / 0.1))):
            t += 0.1
            out = s.update(t, 0.1, True, frames())
        return s, t, out

    saved = muse.args.fit
    muse.args.fit = 0.0
    _, _, out = run(tense, 90)
    held = out["settle"]
    check("on one scale a tense visitor sits near the faint glow", held < 0.15, f"{held:.2f}")
    muse.args.fit = 0.75
    s, t, out = run(tense, 10)
    check("the calm point is not fitted before they have sat a while",
          s.calm_point() == muse.args.calm, s.calm_point())
    s, t, out = run(tense, 80, s, t)
    want = muse.args.calm + 0.75 * max(-muse.FIT_LIMIT, min(muse.FIT_LIMIT, s.usual - muse.args.calm))
    check("then it moves three quarters of the way to where they sit",
          s.usual < 0.4 and abs(s.calm_point() - want) < 1e-9, (s.usual, s.calm_point()))
    check("and the lamps come up toward the calm point's brightness",
          out["settle"] > held + 0.1, f"{held:.2f} -> {out['settle']:.2f}")
    s, t, out = run(relaxed, 60, s, t)
    check("relaxing from there lights the room", out["settle"] > 0.8, f"{out['settle']:.2f}")
    muse.args.fit = 0.0
    check("a new fit applies at once", s.calm_point() == muse.args.calm, s.calm_point())
    muse.args.fit = 0.75
    _, _, natural = run(relaxed, 60, muse.Settle())
    muse.args.fit = 0.0
    _, _, flat = run(relaxed, 60, muse.Settle())
    muse.args.fit = 0.75
    check("a natural is held to a higher calm point, but still glows above it",
          muse.args.start < natural["settle"] < flat["settle"],
          f"{natural['settle']:.2f} vs {flat['settle']:.2f}")
    s.reset()
    check("the next visitor starts unfitted", s.usual is None and s.calm_point() == muse.args.calm)
    muse.args.reference = "arrival"
    s.usual = 0.3
    check("against arrival nothing is fitted", s.calm_point() == muse.args.calm)
    muse.args.reference = "absolute"
    muse.args.fit = saved

def adapters():
    print("which Bluetooth radio")
    root = tempfile.mkdtemp()

    def radio(name, bus, blocked=False):
        os.makedirs(os.path.join(root, "devices", bus, name))
        os.makedirs(os.path.join(root, "bt", name, "rfkill0"))
        os.symlink(os.path.join(root, "devices", bus, name), os.path.join(root, "bt", name, "device"))
        for flag in ("soft", "hard"):
            open(os.path.join(root, "bt", name, "rfkill0", flag), "w").write("1" if blocked and flag == "soft" else "0")

    saved = (muse.SYS_BLUETOOTH, muse.args.adapter, muse.adapter)
    muse.SYS_BLUETOOTH, muse.args.adapter = os.path.join(root, "bt"), "auto"
    try:
        radio("hci0", "serial0")                      # built-in, first in the list
        os.makedirs(os.path.join(root, "bt", "hci0:16"))   # a connection, not a radio
        check("without a dongle, the built-in radio", muse._choose_adapter() == "hci0")
        radio("hci1", "usb3/3-1")
        check("a dongle plugged in always wins", muse._choose_adapter() == "hci1")
        open(os.path.join(root, "bt", "hci1", "rfkill0", "soft"), "w").write("1")
        check("but not while it is switched off", muse._choose_adapter() == "hci0")
        check("and the choice goes to bleak", muse._bluez() == {"adapter": "hci0"})
    finally:
        muse.SYS_BLUETOOTH, muse.args.adapter, muse.adapter = saved


def life():
    print("a head, not a table")
    np = muse.np
    t = np.arange(512) / muse.PPG_FS
    hiss = np.random.default_rng(0).normal(0, 50, 512)
    beat = muse._pulse_clarity(list(2000 + 300 * np.sin(2 * np.pi * 1.2 * t) + hiss))
    table = muse._pulse_clarity(list(2000 + hiss))
    check("a heartbeat under the pulse sensor is plain", beat > 100, beat)
    check("a table shows none", table < 20, table)
    check("lying on a table is not a head", not muse._alive(0.0022, 4.0))
    check("sitting still with a pulse is", muse._alive(0.0028, 300.0))
    check("putting it on blurs the pulse, but it moves", muse._alive(0.015, 8.0))
    check("no pulse data leaves it to the electrodes", muse._alive(0.0027, None))


def contact():
    print("contact, with numbers from a real head and a real table")
    m = muse.Muse()
    on = ({"TP9": 220, "AF7": 595, "AF8": 331, "TP10": 214},       # firmly on, at a screen
          {"TP9": 6e4, "AF7": 6e6, "AF8": 1e6, "TP10": 6e4})
    check("a frowning forehead is still on a head",
          sorted(m._contact(*on)) == sorted(muse.EEG_CHANS), m._contact(*on))
    table = ({"TP9": 484, "AF7": 449, "AF8": 374, "TP10": 524},    # lying there, hissing
             {"TP9": 5e6, "AF7": 2.9e6, "AF8": 3.6e6, "TP10": 4e6})
    check("lying on the table nothing is", m._contact(*table) == [], m._contact(*table))
    tonight = ({"TP9": 205, "AF7": 1106, "AF8": 367, "TP10": 407},  # firmly on, read 2/4
               {"TP9": 7e4, "AF7": 1e6, "AF8": 2e5, "TP10": 1e6})
    check("a loud left forehead and a noisy right ear still make 4/4",
          sorted(m._contact(*tonight)) == sorted(muse.EEG_CHANS), m._contact(*tonight))
    one = ({"TP9": 220, "AF7": 595, "AF8": 331, "TP10": 300},      # hair under one ear
           {"TP9": 6e4, "AF7": 6e6, "AF8": 1e6, "TP10": 4e6})
    check("one ear on is enough to trust the forehead",
          sorted(m._contact(*one)) == ["AF7", "AF8", "TP9"], m._contact(*one))
    check("and the lifted ear's hiss is not taken for a clenched jaw",
          m._emg(one[1], m._contact(*one)) == 6e4, m._emg(one[1], m._contact(*one)))


def steady():
    print("steady brain signal")
    m, t = muse.Muse(), 100.0

    def fill(n, level):
        m.signal.clear()
        for i in range(120):
            m.signal.append((t + i * 0.1, n, level(i)))

    fill(4, lambda i: 400 - 2.5 * i)
    check("electrodes still settling onto the skin are not steady", not m._steady(t + 12))
    fill(4, lambda i: 50 + i % 3)
    check("a level that holds on enough electrodes is", m._steady(t + 12))
    fill(2, lambda i: 50)
    check("two electrodes are not enough", not m._steady(t + 12))
    fill(4, lambda i: 50)
    check("nor is a few seconds of it", not m._steady(t + 5))

    s = muse.Settle()
    out = s.update(1.0, 0.1, True, {"alpha": 0.2}, steady=False)
    check("no baseline is learned before then", out["phase"] == "settling" and s.t0 is None,
          out["phase"])


async def commands():
    print("live tuning")
    m = muse.Muse()
    m.settle.frozen, m.settle.level = True, 0.3
    saved = (muse.args.start, muse.args.up, muse.args.down, muse.args.calm, muse.args.range,
             muse.args.model, muse.args.reference)
    loop = asyncio.get_running_loop()
    stream = io.StringIO("set up 0.25\nset start 0.5\nset bogus 1\nset down x\nnonsense\n"
                         "set weight alpha 1.5\nset weight nonsense 2\n"
                         "set calm 0.55\nset range 0.2\nset model build\nset model nonsense\n")
    saved_weights = dict(muse.WEIGHTS)
    await loop.run_in_executor(None, muse._read_commands, loop, m, stream)
    await asyncio.sleep(0.05)
    try:
        check("set changes the curve under a running session",
              muse.args.up == 0.25 and muse.args.down == saved[2], (muse.args.up, muse.args.down))
        check("a new start level moves the lamps there now",
              m.settle.level == 0.5 and muse.args.start == 0.5, m.settle.level)
        check("a weight changes under a running session, unknown signals ignored",
              muse.WEIGHTS["alpha"] == 1.5 and "nonsense" not in muse.WEIGHTS, muse.WEIGHTS)
        check("the calm point, range and lamp model change too, unknown models ignored",
              muse.args.calm == 0.55 and muse.args.range == 0.2 and muse.args.model == "build",
              (muse.args.calm, muse.args.range, muse.args.model))
        stream = io.StringIO("set reference arrival\nset reference nonsense\n")
        await loop.run_in_executor(None, muse._read_commands, loop, m, stream)
        await asyncio.sleep(0.05)
        check("switching to their arrival learns the baseline afresh",
              muse.args.reference == "arrival" and not m.settle.frozen and m.settle.t0 is None,
              (muse.args.reference, m.settle.frozen))
        m.settle.level = 0.4
        m.tune("reference", "absolute")
        check("and back on one scale the lamps glide on from where they are",
              muse.args.reference == "absolute" and m.settle.frozen and m.settle.level == 0.4,
              (muse.args.reference, m.settle.frozen, m.settle.level))
    finally:
        (muse.args.start, muse.args.up, muse.args.down,
         muse.args.calm, muse.args.range, muse.args.model, muse.args.reference) = saved
        muse.WEIGHTS.clear()
        muse.WEIGHTS.update(saved_weights)


def pruning():
    print("session logs kept within bounds")
    d = tempfile.mkdtemp()
    for i, name in enumerate(("a.jsonl", "b.jsonl", "c.jsonl")):
        path = os.path.join(d, name)
        open(path, "w").write("x" * 1000)
        os.utime(path, (1000 + i, 1000 + i))
    muse._prune(d, 2500)
    check("the oldest go first, until the rest fit", sorted(os.listdir(d)) == ["b.jsonl", "c.jsonl"],
          sorted(os.listdir(d)))
    muse._prune(os.path.join(d, "missing"), 1)
    check("no folder yet is fine", True)


def baselines():
    print("baselines")
    # stillness barely moves while it is learned, the way a 12 s average does
    still = muse.Baseline(True, ratio=True)
    for i in range(110):
        still.observe(1.38e-3 + 1e-5 * math.sin(i))
    still.freeze()
    check("a breath more movement than at arrival is not total tension",
          still.score(1.8e-3) > 0.3, f"{still.score(1.8e-3):.3f}")
    check("twice the movement is one step tenser", abs(still.score(2.76e-3) - 0.269) < 0.01,
          f"{still.score(2.76e-3):.3f}")
    check("half the movement is one step calmer", abs(still.score(0.69e-3) - 0.731) < 0.01,
          f"{still.score(0.69e-3):.3f}")
    hr = muse.Baseline(True, floor=5.0)
    for i in range(110):
        hr.observe(70 + 0.5 * math.sin(i))
    hr.freeze()
    check("a few beats faster is not total tension", hr.score(76) > 0.2, f"{hr.score(76):.3f}")


def control_packets(text):
    """Muse control replies: 20-byte packets, length byte then <=19 chars."""
    out = []
    for i in range(0, len(text), 19):
        chunk = text[i:i + 19].encode()
        out.append(bytearray([len(chunk)]) + chunk + b"\x00" * (19 - len(chunk)))
    return out

def eeg_packet(idx, t0, ch, amp=40, noise=None):
    """A 10 Hz wave; with noise, an electrode in the air instead: ~125 uV of
    broadband hiss, inside the level an electrode on skin shows."""
    vals = [2048 + int(amp * math.sin(2 * math.pi * 10 * (t0 + k / 256.0) + ch))
            + (int(noise.gauss(0, 256)) if noise else 0) for k in range(12)]
    vals = [min(4095, max(0, v)) for v in vals]
    bits = 0
    for v in vals:
        bits = (bits << 12) | (v & 0xFFF)
    return bytearray(idx.to_bytes(2, "big") + bits.to_bytes(18, "big"))

class FakeClient:
    behaviour = {}
    last = None
    races = 0                     # connects still to lose to BlueZ's race
    setup_races = 0               # links that come up half-made

    def __init__(self, device, disconnected_callback=None, timeout=None, **kw):
        self.cb = disconnected_callback
        self.notify = {}
        self.writes = []          # (t, cmd)
        self.delivered = []       # (t, reply)
        self.disconnect_calls = 0
        self.streaming = None
        self.b = dict(FakeClient.behaviour)
        FakeClient.last = self

    async def connect(self):
        mode = self.b.get("connect", "ok")
        if mode == "raise":
            raise RuntimeError("failed to discover services, device disconnected")
        if mode == "hang":
            await asyncio.sleep(3600)
        if mode == "race" and FakeClient.races > 0:
            FakeClient.races -= 1
            raise RuntimeError("failed to discover services, device disconnected")

    async def disconnect(self):
        self.disconnect_calls += 1
        if self.streaming:
            self.streaming.cancel()

    async def start_notify(self, uuid, handler):
        if FakeClient.setup_races > 0 and not self.notify:
            FakeClient.setup_races -= 1
            raise RuntimeError("Service Discovery has not been performed yet")
        self.notify[uuid] = handler

    async def write_gatt_char(self, uuid, data, response=False):
        cmd = bytes(data[1:-1]).decode()
        self.writes.append((time.monotonic(), cmd))
        replies = {
            "v1": ('{"ap":"headset","sp":"Blackcomb_revB","fw":"1.0.27","rc":0}', 0.05),
            "p21": ('{"rc":0}', self.b.get("preset_delay", 0.4)),
            "s": ('{"hn":"Muse-3670","sn":"4302","bp":55,"rc":0}', self.b.get("s_delay", 0.8)),
            "d": ('{"rc":0}', 0.05),
            "k": ('{"rc":0}', 0.05),
            "h": ('{"rc":0}', 0.05),
        }
        if cmd in replies:
            text, delay = replies[cmd]
            asyncio.get_running_loop().call_later(delay, self._reply, text)
        if cmd == "d" and not self.b.get("silent"):
            self.streaming = asyncio.create_task(self._stream())

    def _reply(self, text):
        self.delivered.append((time.monotonic(), text))
        for pkt in control_packets(text):
            self.notify[muse.CONTROL](None, pkt)

    async def _stream(self):
        idx = {ch: 100 for ch in muse.EEG_CHANS}
        skip = self.b.get("skip_every")        # drop every Nth packet on TP9
        off_after = self.b.get("off_after")    # taken off a head: ~2uV, not ~40
        # or lying on a table picking up hiss, which the level alone missed
        air_rng = __import__("random").Random(1) if self.b.get("air") else None
        n = 0
        t = 0.0
        started = time.monotonic()
        try:
            while time.monotonic() - started < self.b.get("stream_for", 4.0):
                off = off_after is not None and t >= off_after
                amp = 2 if off else 40
                air = air_rng if off and air_rng else None
                for i, (ch, uuid) in enumerate(muse.EEG_CHANS.items()):
                    idx[ch] = (idx[ch] + 1) & 0xFFFF
                    if skip and ch == "TP9" and n % skip == 0:
                        continue                   # the headband sent it; we lost it
                    self.notify[uuid](None, eeg_packet(idx[ch], t, i, amp, air))
                acc = (0).to_bytes(2, "big") + b"".join(
                    int(v).to_bytes(2, "big", signed=True) for v in (0, 0, 16384) * 3)
                self.notify[muse.ACCEL](None, bytearray(acc))
                n += 1
                t += 12 / 256.0
                await asyncio.sleep(12 / 256.0)
        except asyncio.CancelledError:
            return
        if self.cb:
            self.cb(self)                           # the headband hangs up

class Sink:
    def __init__(self): self.frames = []
    def write(self, line): self.frames.append(json.loads(line))

muse.BleakClient = FakeClient
muse.CONNECT_TIMEOUT = 1.0
dev = type("D", (), {"address": "00:55:DA:B8:36:70", "name": "Muse-3670"})()

async def lifecycle():
    # 1. a connect that raises must still tear down
    FakeClient.behaviour = {"connect": "raise"}
    try:
        await muse.run_session(dev, muse.Muse())
        check("failed connect propagates", False, "no exception")
    except RuntimeError:
        check("failed connect propagates", True)
    check("failed connect is torn down", FakeClient.last.disconnect_calls == 1,
          f"disconnect called {FakeClient.last.disconnect_calls}x")

    # 2. a connect that hangs must time out AND tear down
    FakeClient.behaviour = {"connect": "hang"}
    t0 = time.monotonic()
    try:
        await muse.run_session(dev, muse.Muse())
        check("hung connect times out", False, "returned")
    except asyncio.TimeoutError:
        check("hung connect times out", time.monotonic() - t0 < 3, f"{time.monotonic()-t0:.1f}s")
    check("hung connect is torn down", FakeClient.last.disconnect_calls == 1,
          f"disconnect called {FakeClient.last.disconnect_calls}x")

    # 3. the race from the log: late preset ack must not release 'd' early
    FakeClient.behaviour = {"preset_delay": 0.4, "s_delay": 0.8, "stream_for": 1.0}
    muse.writer = Sink()
    await muse.run_session(dev, muse.Muse())
    c = FakeClient.last
    d_at = next(t for t, cmd in c.writes if cmd == "d")
    s_reply = next(t for t, r in c.delivered if '"hn"' in r)
    check("'d' waits for the status reply", d_at >= s_reply,
          f"d at +{d_at - s_reply:+.3f}s relative to status reply")
    order = [cmd for _, cmd in c.writes if cmd in ("v1", "p21", "s", "d")]
    check("commands go out in order", order == ["v1", "p21", "s", "d"], order)

    # 4. worse: preset ack later than its own timeout, arriving mid-'s'-wait
    FakeClient.behaviour = {"preset_delay": 2.3, "s_delay": 0.6, "stream_for": 1.0}
    await muse.run_session(dev, muse.Muse())
    c = FakeClient.last
    d_at = next(t for t, cmd in c.writes if cmd == "d")
    s_reply = next(t for t, r in c.delivered if '"hn"' in r)
    check("a stray late ack cannot stand in for the status reply", d_at >= s_reply,
          f"d at {d_at - s_reply:+.3f}s relative to status reply")

    # 5. clean stream: full rate, no loss, frames produced, torn down at the end
    FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05, "stream_for": 4.0}
    m = muse.Muse()
    muse.writer = Sink()
    await muse.run_session(dev, m)
    frames = muse.writer.frames
    live = [f for f in frames if f["pps"] > 0]
    check("frames produced", len(frames) > 10, f"{len(frames)} frames")
    check("full rate measured", live and 75 < live[-1]["pps"] < 95,
          f"pps {live[-1]['pps'] if live else None}")
    check("no loss on a clean stream", m.lost == 0, f"lost {m.lost}")
    check("session torn down", FakeClient.last.disconnect_calls >= 1)
    check("drop counted", m.drops == 1, m.drops)

    # 6. lossy stream: gaps counted, buffer stays time-correct
    FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05,
                            "stream_for": 4.0, "skip_every": 4}
    m = muse.Muse()
    muse.writer = Sink()
    await muse.run_session(dev, m)
    frames = muse.writer.frames
    check("lost packets counted", m.lost > 5, f"lost {m.lost}")
    lossy = [f for f in frames if f.get("loss", 0) > 0]
    check("loss reported in frames", bool(lossy),
          f"loss {lossy[-1]['loss'] if lossy else None}")
    tp9, af7 = len(m.eeg["TP9"]), len(m.eeg["AF7"])
    check("gaps are bridged, not spliced", abs(tp9 - af7) <= 12,
          f"TP9 {tp9} vs AF7 {af7} samples")
    amps = [f["channels"]["TP9"] for f in frames if f["channels"].get("TP9")]
    check("no step artifacts from gaps", amps and max(amps) < 300,
          f"TP9 max {max(amps) if amps else None:.0f}uV (signal is 80uV p2p)")

    # 7. watcher: a silent session must not borrow the previous session's packets
    FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05,
                            "silent": True, "stream_for": 0}
    m = muse.Muse()
    m.total_packets = 500                # left over from an earlier session
    records = []
    class H(__import__("logging").Handler):
        def emit(self, r): records.append(r.getMessage())
    h = H(); muse.log.addHandler(h)
    async def hangup():
        await asyncio.sleep(1.5)
        FakeClient.last.cb(FakeClient.last)
    asyncio.create_task(hangup())
    await muse.run_session(dev, m)
    await asyncio.sleep(0.2)
    muse.log.removeHandler(h)
    check("silent session is not reported as streaming",
          not any("first eeg packet" in r for r in records), [r for r in records if "eeg" in r])
    pending = [t for t in asyncio.all_tasks() if "_first_data_watch" in repr(t)]
    check("watcher cancelled with its session", not pending, f"{len(pending)} still running")



async def stability():
    print("stability ledger")
    muse.RETRY_DELAY = 0.2

    async def one_muse(address=None):
        return [dev]
    muse.find_muse = one_muse

    # a connect that fails is an attempt and a failure, not a link
    FakeClient.behaviour = {"connect": "raise"}
    m = muse.Muse()
    try:
        await muse.run_session(dev, m)
    except RuntimeError:
        pass
    st = m.stability
    check("failed connect counted", st.attempts == 1 and sum(st.failures.values()) == 1,
          f"attempts {st.attempts}, failures {st.failures}")
    check("failed connect is not a link", not st.sessions and st.drops == 0)

    # a link the headband ends is a drop, with its length on the books
    FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05, "stream_for": 1.0}
    m = muse.Muse()
    muse.writer = Sink()
    await muse.run_session(dev, m)
    st = m.stability
    check("dropped link counted", st.drops == 1 and len(st.sessions) == 1,
          f"drops {st.drops}, sessions {st.sessions}")
    check("link length recorded", st.sessions and 0.8 < st.sessions[0] < 3.0,
          f"{st.sessions}")

    muse.LOCK_PATH = os.path.join(tempfile.mkdtemp(), "muse.lock")
    muse.BLUETOOTHCTL = "no-such-bluetoothctl"
    # a soak that ends on its own timer must not count its own shutdown as a drop
    saved = sys.stdout
    sys.stdout = open(os.devnull, "w")
    try:
        FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05, "stream_for": 60}
        muse.args.soak = 3 / 60
        records = []

        class H(__import__("logging").Handler):
            def emit(self, r):
                records.append(r.getMessage())
        h = H()
        muse.log.addHandler(h)
        await muse.main()
        muse.log.removeHandler(h)
    finally:
        sys.stdout.close()
        sys.stdout = saved
        muse.args.soak = None
    summary = [r for r in records if r.startswith("stability over")]
    check("soak prints a summary", bool(summary), summary)
    check("soak's own shutdown is not a drop",
          any("0 drop(s)" in r for r in records), [r for r in records if "drop" in r])
    up = float(summary[0].split("link up ")[1].split("%")[0]) if summary else 0
    check("uptime measured", up > 60, f"{up}% (connect takes part of a 3s soak)")

    # a flapping link: several drops, each one on the books
    sys.stdout = open(os.devnull, "w")
    try:
        FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05, "stream_for": 0.8}
        muse.args.soak = 5 / 60
        records.clear()
        muse.log.addHandler(h)
        await muse.main()
        muse.log.removeHandler(h)
    finally:
        sys.stdout.close()
        sys.stdout = saved
        muse.args.soak = None
    drops = [r for r in records if "drop(s)" in r and not r.startswith("stability:")]
    n = int(drops[0].split()[0]) if drops else 0
    check("flapping link counts every drop", n >= 2, drops)


async def off_head():
    print("off a head")
    muse.RETRY_DELAY = 0.2
    muse.BLUETOOTHCTL = "no-such-bluetoothctl"
    hold, drop, steady_for = muse.OFF_HEAD_HOLD, muse.SESSION_DROP, muse.STEADY_FOR
    muse.OFF_HEAD_HOLD, muse.SESSION_DROP, muse.STEADY_FOR = 0.5, 2.0, 0.5
    began = []

    class Began(__import__("logging").Handler):
        def emit(self, r):
            if r.getMessage().startswith("new session"):
                began.append(r)
    log_began = Began()
    muse.log.addHandler(log_began)
    try:
        # worn for 3s, then taken off and left lying there switched on
        FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05,
                                "stream_for": 10.0, "off_after": 3.0}
        m = muse.Muse()
        muse.writer = Sink()
        t0 = time.monotonic()
        await asyncio.wait_for(muse.run_session(dev, m), 20)
        frames = muse.writer.frames
        check("worn while on a head", any(f["worn"] for f in frames))
        check("not worn once taken off", not frames[-1]["worn"], frames[-1])
        check("the link stays up while it lies there switched on",
              time.monotonic() - t0 > 9.5 and m.drops == 1,
              f"{time.monotonic() - t0:.1f}s, drops {m.drops}")
        check("a steady signal started a visitor", len(began) == 1, len(began))
        check("and taking it off forgets them", m.settle.t0 is None)

        # taken off and left lying on the table, hissing within a normal level
        FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05,
                                "stream_for": 8.0, "off_after": 3.0, "air": True}
        m = muse.Muse()
        muse.writer = Sink()
        await muse.run_session(dev, m)
        last = muse.writer.frames[-1]
        check("electrodes in the air are not on a head",
              not last["worn"] and last["contact"] == 0, (last["contact"], last["noise"]))

        # never put on: nothing is worn and nobody is a visitor
        FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05,
                                "stream_for": 5.0, "off_after": 0.0}
        m = muse.Muse()
        muse.writer = Sink()
        await muse.run_session(dev, m)
        frames = muse.writer.frames
        check("never worn is not worn", frames and not any(f["worn"] for f in frames))
        check("and starts no visitor", m.settle.t0 is None)
    finally:
        muse.OFF_HEAD_HOLD, muse.SESSION_DROP, muse.STEADY_FOR = hold, drop, steady_for
        muse.log.removeHandler(log_began)

    print("reconnects")
    # three connects lost to BlueZ's race, then a link that drops, then a
    # headband that is switched off and never seen again
    scans = []

    async def then_gone(address=None):
        scans.append(1)
        return [dev] if len(scans) == 1 else []
    muse.find_muse = then_gone
    records = []

    class H(__import__("logging").Handler):
        def emit(self, r):
            records.append(r.getMessage())
    h = H()
    muse.log.addHandler(h)
    try:
        FakeClient.races, FakeClient.setup_races = 2, 2
        FakeClient.behaviour = {"connect": "race", "preset_delay": 0.05,
                                "s_delay": 0.05, "stream_for": 1.0}
        m = muse.Muse()
        muse.writer = Sink()
        try:
            await asyncio.wait_for(muse._run(m), 5)
            kept = False
        except asyncio.TimeoutError:
            kept = True
        st = m.stability
        check("lost races, in connect or in setup, are retried at once, not rescanned",
              st.attempts == 5 and st.drops == 1, f"attempts {st.attempts}, drops {st.drops}")
        check("a headband that goes away is scanned for, not given up on",
              kept and len(scans) > 3, f"{len(scans)} scans")
        missing = [r for r in records if r.startswith("no Muse in range")]
        check("and said once, not on every scan", len(missing) == 1, missing)
        # a link that had been working drops: straight back to the same
        # headband, without the wait or a rescan
        scans.clear()
        glitch = muse.GLITCH_AFTER
        muse.GLITCH_AFTER = 0.5
        FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05, "stream_for": 1.0}
        m = muse.Muse()
        try:
            await asyncio.wait_for(muse._run(m), 4.5)
        except asyncio.TimeoutError:
            pass
        finally:
            muse.GLITCH_AFTER = glitch
        check("a dropped link comes straight back to the same headband",
              len(scans) == 1 and m.stability.drops >= 2,
              f"{len(scans)} scans, {m.stability.drops} drops")
    finally:
        muse.log.removeHandler(h)
        FakeClient.races = FakeClient.setup_races = 0

    print("bridge brightness")
    a = muse_bridge.args
    a.min_value, a.max_value = 13, 200
    check("off a head is dark", muse_bridge._target({"worn": False, "settle": 0.8}) == 0)
    check("on a head, unsettled, is 5%", muse_bridge._target({"worn": True, "settle": 0.0}) == 13)
    check("on a head, settled, is full", muse_bridge._target({"worn": True, "settle": 1.0}) == 200)
    check("nothing heard yet is dark", muse_bridge._target({}) == 0)
    now = 1000.0
    held = muse_bridge._holding
    check("worn, the lamps are the headband's", held({"worn": True, "_seen": now}, now))
    check("off a head they are left to the mic", not held({"worn": False, "_seen": now}, now))
    check("a moment's silence keeps them",
          held({"worn": True, "contact": 4, "_seen": now - 2}, now))
    check("a link lost on a head holds them while it reconnects",
          held({"worn": True, "contact": 4, "_seen": now - 20}, now))
    check("but not once it must be flat or switched off",
          not held({"worn": True, "contact": 4, "_seen": now - 31}, now))
    check("lost just after taking it off, they go after 3 s",
          not held({"worn": True, "contact": 0, "_seen": now - 4}, now))
    check("and nothing heard yet holds nothing", not held({}, now))


def beats():
    print("heartbeats in the pulse signal")
    import random
    rng = random.Random(3)
    fs = muse.PPG_FS
    np = muse.np

    def pulse_wave(period, invert, noise, secs=40.0):
        """A pulse every so often: a steep rise, a slow fall with a dicrotic
        notch, swelling with the breath, on a wandering baseline, as the
        forehead sensor counts it or the other way up."""
        times, t = [], 1.0
        while t < secs:
            times.append(t)
            t += period * (1 + rng.uniform(-0.04, 0.04))
        amp = 2000.0
        raw = []
        for i in range(int(secs * fs)):
            ti = i / fs
            v = 0.0
            sw = 1 + 0.25 * math.sin(2 * math.pi * 0.25 * ti)
            for b in times:
                if 0 <= ti - b < 1.5:
                    u = (ti - b) / 0.12
                    v += sw * amp * u * math.exp(1 - u)
                    if ti - b >= 0.3:
                        u2 = (ti - b - 0.3) / 0.1
                        v += sw * 0.4 * amp * u2 * math.exp(1 - u2)
            v += 3 * amp * math.sin(2 * math.pi * 0.1 * ti) + rng.gauss(0, noise * amp)
            raw.append(int(200000 + (-v if invert else v)))
        return times, raw

    def detect(raw):
        """As sample() drives it: packets of six as they arrive, with the
        radio's jitter, and a step every 0.1 s."""
        det = muse.Beats()
        ppg, found, step = [], [], 0.0
        for i in range(0, len(raw) - 5, 6):
            arrived = (i + 5) / fs + rng.uniform(0.0, 0.03)
            det.arrived(6, arrived)
            ppg += raw[i:i + 6]
            if arrived < step:
                continue
            step += 0.1
            window = np.asarray(ppg[-int(8 * fs):])
            bpm = muse._heart_rate(window) if len(window) >= int(6 * fs) else None
            beat = det.update(window, bpm)
            if beat:
                found.append(beat)
        return found

    for name, period, invert, noise in (("at 70 bpm", 60 / 70, False, 0.05),
                                        ("counted the other way up", 60 / 70, True, 0.05),
                                        ("at 50 bpm", 60 / 50, False, 0.05),
                                        ("at 120 bpm", 60 / 120, False, 0.05),
                                        ("at 70 bpm in noise", 60 / 70, False, 0.15),
                                        ("at 120 bpm in noise", 60 / 120, True, 0.15)):
        times, raw = pulse_wave(period, invert, noise)
        found = detect(raw)
        truth = [b for b in times if 8.0 < b < 39.5]    # the rate needs 6 s first
        got = [t for t, _ in found if t > 8.0]
        offsets = []
        for b in truth:
            near = min(got, key=lambda t: abs(t - b)) if got else None
            if near is not None and abs(near - b) < period / 2:
                offsets.append(near - b)
        mean = sum(offsets) / len(offsets) if offsets else 0.0
        spread = (sum((o - mean) ** 2 for o in offsets) / len(offsets)) ** 0.5 if offsets else 1.0
        check(f"every beat found once {name}", abs(len(got) - len(truth)) <= 1 and len(offsets) == len(truth),
              f"{len(got)} found, {len(offsets)} matched, of {len(truth)}")
        check(f"each within 40 ms of the last {name}", spread < 0.04, f"spread {spread * 1000:.0f} ms")
        check(f"close to the pulse's rise {name}", abs(mean) < 0.12, f"mean {mean * 1000:+.0f} ms")
        check(f"the interval is the heart's {name}",
              bool(found) and abs(found[-1][1] - period) < 0.05 * period, f"{found[-1][1]:.3f} vs {period:.3f}")


def heartbeat():
    print("bridge flares on the beat")
    hb = muse_bridge.Heartbeat()
    # a beat seen 0.3 s after it happened, the next expected 0.8 s after it
    hb.observe(999.7, 0.8, 0.2, 1000.0)
    check("the flare waits for the next beat, a lead early",
          abs(hb.next_at - 1000.3) < 1e-9 and hb.level(1000.0) == 0)
    hb.tick(1000.29)
    check("not before", hb.fired_at is None)
    hb.tick(1000.3)
    check("on time", hb.fired_at == 1000.3 and hb.level(1000.3) == 1.0)
    check("and falls away", 0.3 < hb.level(1000.45) < 0.4 and hb.level(1001.5) == 0)
    hb.observe(999.7, 0.8, 0.2, 1000.4)
    check("the same beat again changes nothing", abs(hb.next_at - 1001.1) < 1e-9)
    for now in (1001.1, 1001.9, 1002.7):
        hb.tick(now)
    check("carries on for two beats the detector missed, then stops",
          hb.fired_at == 1001.9 and hb.next_at is None)
    hb.observe(1002.4, 0.8, 0.2, 1003.5)
    check("a beat late for its flare is flared at once",
          hb.fired_at == 1003.5 and hb.next_at > 1003.5)
    hb.clear()
    check("off a head there is no flare", hb.level(1004.0) == 0 and hb.next_at is None)


HARNESS = """
import os, sys, asyncio
sys.path.insert(0, %r)
import test_muse
from test_muse import muse, FakeClient, dev
muse.LOCK_PATH = os.environ["LOCK"]
muse.LOCK_WAIT = float(os.environ.get("LOCK_WAIT", "12"))
muse.BLUETOOTHCTL = os.environ.get("BTCTL", "no-such-bluetoothctl")
muse.STEADY_FOR = 1.0
muse.RETRY_DELAY = 0.2
FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05, "stream_for": 600}
async def one(address=None):
    return [dev]
muse.find_muse = one
disconnect, write = FakeClient.disconnect, FakeClient.write_gatt_char
async def loud_disconnect(self):
    print("FAKE disconnect", file=sys.stderr, flush=True)
    await disconnect(self)
async def loud_write(self, uuid, data, response=False):
    if bytes(data[1:-1]) == b"h":
        print("FAKE halt", file=sys.stderr, flush=True)
    await write(self, uuid, data, response)
FakeClient.disconnect, FakeClient.write_gatt_char = loud_disconnect, loud_write
try:
    asyncio.run(muse.main())
except KeyboardInterrupt:
    pass
"""


def shutdown():
    print("shutdown and exclusivity (real processes, real signals)")
    work = tempfile.mkdtemp()
    harness = os.path.join(work, "harness.py")
    with open(harness, "w") as f:
        f.write(HARNESS % HERE)
    lock = os.path.join(work, "muse.lock")

    def spawn(stdin=None, **env):
        # a background job inherits SIGINT as ignored — reproduce that
        p = subprocess.Popen(
            [sys.executable, "-u", harness], stdin=stdin, stdout=subprocess.DEVNULL,
            stderr=subprocess.PIPE, text=True, env=dict(os.environ, LOCK=lock, **env),
            preexec_fn=lambda: signal.signal(signal.SIGINT, signal.SIG_IGN))
        lines = []
        threading.Thread(target=lambda: [lines.append(l.rstrip()) for l in p.stderr],
                         daemon=True).start()
        return p, lines

    def saw(lines, text, timeout):
        end = time.time() + timeout
        while time.time() < end:
            if any(text in l for l in lines):
                return True
            time.sleep(0.05)
        return False

    for sig in (signal.SIGTERM, signal.SIGINT):
        name = signal.Signals(sig).name
        p, lines = spawn()
        streaming = saw(lines, "streaming", 10)
        p.send_signal(sig)
        try:
            code = p.wait(timeout=12)
        except subprocess.TimeoutExpired:
            p.kill()
            code = None
        check(f"{name} stops the session", streaming and code == 0, f"exit {code}")
        check(f"{name} halts the headband", saw(lines, "FAKE halt", 1))
        check(f"{name} disconnects", saw(lines, "FAKE disconnect", 1))
        check(f"{name} prints the summary", saw(lines, "stability over", 1))

    # a second session while one is running is refused, not left to fight
    a, a_lines = spawn()
    saw(a_lines, "streaming", 10)
    b, b_lines = spawn(LOCK_WAIT="1")
    try:
        b_code = b.wait(timeout=8)
    except subprocess.TimeoutExpired:
        b.kill()
        b_code = None
    check("second session is refused", b_code == 1, f"exit {b_code}")
    check("and says why", saw(b_lines, "already running", 1))

    # Stop then Start straight away: the new one waits out the old teardown
    a.send_signal(signal.SIGTERM)
    c, c_lines = spawn(LOCK_WAIT="10")
    check("start right after stop gets the headband", saw(c_lines, "streaming", 15))
    a.wait(timeout=10)
    c.send_signal(signal.SIGTERM)
    c.wait(timeout=10)

    # a link left behind by a killed run is released before scanning
    btlog = os.path.join(work, "bt.log")
    btctl = os.path.join(work, "bluetoothctl")
    with open(btctl, "w") as f:
        f.write('#!/bin/sh\n'                        # commands arrive on stdin
                'while read cmd arg; do case "$cmd" in\n'
                '  devices) echo "Device 00:55:DA:B8:36:70 Muse-3670";;\n'
                f'  disconnect) echo "$arg" >> {btlog};;\n'
                'esac; done\n')
    os.chmod(btctl, 0o755)
    d, d_lines = spawn(BTCTL=btctl)
    saw(d_lines, "streaming", 10)
    d.send_signal(signal.SIGTERM)
    d.wait(timeout=10)
    released = open(btlog).read().split() if os.path.exists(btlog) else []
    check("stale link released before scanning", "00:55:DA:B8:36:70" in released, released)
    check("and logged", saw(d_lines, "still holding Muse-3670", 1))

    # the page's Reset baseline: a line down the pipe main.py holds on stdin
    r, r_lines = spawn(stdin=subprocess.PIPE)
    saw(r_lines, "new session", 10)
    r.stdin.write("reset\n")
    r.stdin.flush()
    check("reset on stdin starts the score over", saw(r_lines, "reset by hand", 3))
    end = time.time() + 3
    while time.time() < end and sum("new session" in l for l in r_lines) < 2:
        time.sleep(0.05)
    check("and starts a new session", sum("new session" in l for l in r_lines) >= 2)
    check("without touching the link", not any("FAKE disconnect" in l for l in r_lines))
    r.send_signal(signal.SIGTERM)
    r.wait(timeout=10)


def bridge_reconnect():
    print("bridge")
    got = []

    def serve(stop):
        if os.path.exists(SOCK):
            os.unlink(SOCK)
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        srv.bind(SOCK)
        srv.listen(2)
        srv.settimeout(0.2)
        conns = []
        while not stop.is_set():
            try:
                c, _ = srv.accept()
                c.settimeout(0.1)
                conns.append(c)
            except socket.timeout:
                pass
            for c in conns:
                try:
                    got.extend(l for l in c.recv(4096).decode().splitlines() if l)
                except Exception:
                    pass
        for c in conns:
            c.close()
        srv.close()

    muse_bridge.RETRY_DELAY = 0.2
    stop = threading.Event()
    t = threading.Thread(target=serve, args=(stop,), daemon=True)
    t.start()
    time.sleep(0.3)
    muse_bridge._open_sock()
    muse_bridge._send({"cmd": "aubio_shimmer", "value": 1})
    time.sleep(0.3)
    check("frames reach serial_bridge", any('"value": 1' in g for g in got))

    stop.set()
    t.join()                                   # sparkles restarts under us
    for _ in range(3):
        muse_bridge._send({"cmd": "aubio_shimmer", "value": 2})
        time.sleep(0.1)
    stop2 = threading.Event()
    t2 = threading.Thread(target=serve, args=(stop2,), daemon=True)
    t2.start()
    deadline = time.time() + 3
    while time.time() < deadline and not any('"value": 3' in g for g in got):
        muse_bridge._send({"cmd": "aubio_shimmer", "value": 3})
        time.sleep(0.2)
    stop2.set()
    t2.join()
    check("reconnects after a sparkles restart", any('"value": 3' in g for g in got))


async def recording():
    print("guided test recording")
    saved = (muse.RECORD_DIR, muse.SESSION_DIR, muse.STEADY_FOR, muse.args.anchor)
    muse.RECORD_DIR, muse.SESSION_DIR = tempfile.mkdtemp(), tempfile.mkdtemp()
    muse.STEADY_FOR, muse.args.anchor = 0.5, 1.0
    try:
        FakeClient.behaviour = {"preset_delay": 0.05, "s_delay": 0.05, "stream_for": 8.0}
        m = muse.Muse()
        muse.writer = Sink()
        m.record("desk", 2.0)
        await muse.run_session(dev, m)
        frames = muse.writer.frames
        stages = [f["recording"]["stage"] for f in frames if "recording" in f]
        check("a test learns the baseline first, then runs the condition",
              stages and stages[0] == "baseline" and "condition" in stages, sorted(set(stages)))
        check("and sums itself up when the time is out",
              m.recording is None and m.recorded and m.recorded["outcome"] == "done", m.recorded)
        check("the page gets the result", frames and frames[-1].get("recorded", {}).get("label") == "desk")
        lines = [json.loads(l) for l in open(os.path.join(muse.RECORD_DIR, m.recorded["file"]))]
        kinds = {r["type"] for r in lines}
        check("the file holds raw eeg, accelerometer and every frame",
              {"meta", "eeg", "acc", "frame", "mark", "summary"} <= kinds, sorted(kinds))
        check("with the condition marked", any(r["type"] == "mark" and r["stage"] == "condition"
                                               for r in lines))

        # the same stream, worn, was logged as a session without anyone asking
        m.tune("calm", 0.55)
        m.end_session("stopped")
        logs = [n for n in os.listdir(muse.SESSION_DIR) if n.endswith("_session.jsonl")]
        check("every time the headband is worn it is logged", len(logs) == 1, logs)
        lines = [json.loads(l) for l in open(os.path.join(muse.SESSION_DIR, logs[0]))]
        kinds = {r["type"] for r in lines}
        check("raw, with every frame, a summary and the settings it ran with",
              {"meta", "eeg", "acc", "frame", "summary"} <= kinds
              and "calm" in lines[0]["settings"], sorted(kinds))
        check("a setting changed on the way is marked where it happened",
              any(r["type"] == "set" and r.get("calm") == 0.55 for r in lines))
        frame = next(r for r in lines if r["type"] == "frame")
        check("frames carry the body's raw values for scoring again",
              "still" in frame and "emg" in frame, sorted(frame))
        muse.args.calm = 0.5

        stream = io.StringIO("record desk 60\nrecord ../etc 60\nrecord stop\n")
        calls = []
        fake = __import__("types").SimpleNamespace(
            record=lambda *a: calls.append(("record",) + a),
            stop_recording=lambda: calls.append(("stop",)))
        loop = asyncio.get_running_loop()
        await loop.run_in_executor(None, muse._read_commands, loop, fake, stream)
        await asyncio.sleep(0.05)
        check("tests start and stop from stdin, odd labels refused",
              calls == [("record", "desk", 60.0), ("stop",)], calls)
    finally:
        muse.RECORD_DIR, muse.SESSION_DIR, muse.STEADY_FOR, muse.args.anchor = saved


def bridge_holds():
    print("bridge lamps only while worn (real process)")
    p = subprocess.Popen([sys.executable, "-u", os.path.join(HERE, "muse_bridge.py"),
                          "--dry-run", "--status"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         stderr=subprocess.DEVNULL, text=True)
    out = []
    threading.Thread(target=lambda: [out.append((time.time(), json.loads(l))) for l in p.stdout],
                     daemon=True).start()

    def feed(worn, secs, **extra):
        t0 = time.time()
        while time.time() - t0 < secs:
            p.stdin.write(json.dumps({"worn": worn, "settle": 0.5, "phase": "live",
                                      "contact": 4 if worn else 0, **extra}) + "\n")
            p.stdin.flush()
            time.sleep(0.1)
        return t0

    lying = feed(False, 2.0)
    worn = feed(True, 1.0)
    off = feed(False, 1.5)
    dark = feed(False, 1.0, waiting_glow=0)
    again = feed(False, 1.0)
    gone = time.time()
    time.sleep(2.8)
    p.stdin.close()
    p.wait(timeout=5)
    shimmer = [(t, f) for t, f in out if f.get("cmd") == "aubio_shimmer"]
    done = [t for t, f in out if f.get("cmd") == "headband_done"]
    told = [t for t, f in out if f.get("event") == "brain_status" and f.get("worn")]
    glow = [f["value"] for t, f in shimmer if lying <= t < worn]
    check("switched on and lying around, only the waiting glow is sent",
          glow and all(f.get("waiting") for t, f in shimmer if lying <= t < worn), len(glow))
    check("at a fifth of max straight away, no dark gap after the drift",
          glow and 40 * (1 - muse_bridge.WAITING_DEPTH) - 1 <= glow[0] <= 40, glow[:3])
    check("worn, the lamps are driven by the headband",
          any(not f.get("waiting") for t, f in shimmer if worn <= t < off))
    check("and main.py hears of it at once, not on the next tick",
          told and told[0] - worn < 0.4, f"{(told[0] - worn) if told else None}")
    check("taken off, the waiting glow comes back",
          all(f.get("waiting") for t, f in shimmer if off + 0.3 < t < dark)
          and any(off + 0.3 < t < dark for t, f in shimmer))
    check("a waiting glow of 0 leaves them dark",
          not any(dark + 0.3 < t < again for t, f in shimmer))
    check("switched off, the frames stop",
          not any(t > gone + muse_bridge.CONNECTED_FOR + 0.3 for t, f in shimmer))
    check("and the master is told at once, to hand the lamps back",
          any(gone < t < gone + muse_bridge.CONNECTED_FOR + 0.4 for t in done), done)
    check("as it is when taken off with no waiting glow", any(dark < t < again for t in done), done)
    check("but not when it goes on or comes off a head with the glow on",
          not any(lying <= t < dark for t in done), done)

    # the pulse itself: slow, and only a slight dip
    lo = 1.0 - muse_bridge.WAITING_DEPTH
    check("the glow pulses slightly and slowly, six seconds up and six down",
          0.5 <= lo < 0.8 and 10.0 <= muse_bridge.WAITING_PERIOD <= 20.0,
          (lo, muse_bridge.WAITING_PERIOD))


def music_gate():
    print("music gate")
    # importing builds the module's own bridge; keep it off the real serial log
    os.environ["SPARKLES_SERIAL_LOG"] = os.path.join(tempfile.mkdtemp(), "serial.log")
    import serial_bridge
    b = serial_bridge.SerialBridge.__new__(serial_bridge.SerialBridge)
    b._running, b.music_paused = True, False
    b.colors = json.loads(json.dumps(serial_bridge._DEFAULT_COLORS))
    sent = []
    b.send_line = sent.append

    def client(hello=None):
        ours, theirs = socket.socketpair()
        threading.Thread(target=b._handle_music_client, args=(theirs,), daemon=True).start()
        if hello:
            ours.sendall(hello)
        return ours

    def say(conn, cmd):
        conn.sendall((json.dumps(cmd) + "\n").encode())
        time.sleep(0.1)

    muse_c = client(b'{"hello": "muse"}\n')
    aubio = client()
    b.music_paused = True                          # the headband goes on
    say(aubio, {"cmd": "aubio_midi", "note": 60, "velocity": 90})
    say(muse_c, {"cmd": "aubio_shimmer", "value": 40})
    b.music_paused = False                         # and comes off
    say(aubio, {"cmd": "aubio_midi", "note": 62, "velocity": 90})
    muse_c.close()
    aubio.close()
    check("a headband on a head keeps pitch and keyboard off the lamps",
          not any('"note": 60' in s for s in sent), sent)
    check("while the Muse frames still get through", any('"value": 40' in s for s in sent), sent)
    check("and they are back once it comes off", any('"note": 62' in s for s in sent), sent)
    check("the bridge's hello never reaches the master", not any("hello" in s for s in sent), sent)

    # the headband's colour: the shimmer colour at the calm point, red below
    # it and white above; the microphone's keeps its own rule
    sent.clear()
    muse_c, aubio = client(b'{"hello": "muse"}\n'), client()
    for tone in (-1.0, 0.0, 1.0):
        say(muse_c, {"cmd": "aubio_shimmer", "value": 100, "tone": tone})
    say(aubio, {"cmd": "aubio_shimmer", "value": 100, "scale": 0.0})
    muse_c.close()
    aubio.close()
    frames = [json.loads(s) for s in sent]
    base = b.colors["shimmer"]["hue"] * 255 // 360
    sat = b.colors["shimmer"]["saturation"]
    check("below the calm point the lamps go red", (frames[0]["hue"], frames[0]["saturation"]) == (0, sat),
          frames[0])
    check("at it they take the shimmer colour", (frames[1]["hue"], frames[1]["saturation"]) == (base, sat),
          frames[1])
    check("above it they go white", frames[2]["saturation"] == 0, frames[2])
    check("the microphone's shimmer is coloured as before",
          (frames[3]["hue"], frames[3]["saturation"]) == (base, sat), frames[3])
    check("tone never reaches the master", not any("tone" in f for f in frames), frames)

    # the microphone's shimmer in one of the drift's palettes: the pitch picks
    # the point along it, the headband keeps its own colours
    sent.clear()
    b.colors["shimmer"]["palette"] = 4                 # aurora
    muse_c, aubio = client(b'{"hello": "muse"}\n'), client()
    for scale in (0.0, 0.5, 1.0):
        say(aubio, {"cmd": "aubio_shimmer", "value": 100, "scale": scale})
    say(muse_c, {"cmd": "aubio_shimmer", "value": 100, "tone": 0.0})
    muse_c.close()
    aubio.close()
    frames = [json.loads(s) for s in sent]
    stops = serial_bridge.SHIMMER_PALETTES[4]
    check("in a palette, low notes take its dim end", (frames[0]["hue"], frames[0]["saturation"]) == stops[0],
          frames[0])
    check("the middle of the range its middle", (frames[1]["hue"], frames[1]["saturation"]) == stops[1],
          frames[1])
    check("high notes its bright end", (frames[2]["hue"], frames[2]["saturation"]) == stops[2], frames[2])
    check("the headband's colour is its own still", (frames[3]["hue"], frames[3]["saturation"]) == (base, sat),
          frames[3])
    check("ember is the shimmer's own red to white",
          serial_bridge.palette_colour(serial_bridge.SHIMMER_PALETTES[0], 0.0) == (21, 255)
          and serial_bridge.palette_colour(serial_bridge.SHIMMER_PALETTES[0], 1.0) == (7, 0))
    check("dusk goes the short way round the wheel, past red",
          serial_bridge.palette_colour(serial_bridge.SHIMMER_PALETTES[1], 0.75)[0] in range(0, 20)
          or serial_bridge.palette_colour(serial_bridge.SHIMMER_PALETTES[1], 0.75)[0] > 240)
    b.colors["shimmer"]["palette"] = -1

    # switched on with nobody wearing it: blue, behind music and animations
    b._send_queue, b._append_log = queue.Queue(), lambda *a: None
    b._music_at, b.waiting_held_until = 0.0, 0.0
    sent.clear()
    muse_c, aubio = client(b'{"hello": "muse"}\n'), client()
    say(muse_c, {"cmd": "aubio_shimmer", "value": 40, "waiting": True})
    glow = [json.loads(x) for x in sent]
    check("the waiting glow is blue",
          glow and (glow[0]["hue"], glow[0]["saturation"]) == serial_bridge.WAITING_COLOR
          and "waiting" not in glow[0], glow)
    check("and marked for the master as the waiting glow", glow and glow[0].get("muse") == 2, glow)
    sent.clear()
    say(aubio, {"cmd": "aubio_shimmer", "value": 100, "scale": 0.0})
    say(muse_c, {"cmd": "aubio_shimmer", "value": 40, "waiting": True})
    check("singing has the lamps before it", len(sent) == 1 and '"value": 100' in sent[0], sent)
    b._music_at = time.monotonic() - serial_bridge.WAITING_YIELD - 0.1
    b.send({"cmd": "hearth"})
    sent.clear()
    say(muse_c, {"cmd": "aubio_shimmer", "value": 40, "waiting": True})
    check("a hearth from the website has them too", not sent, sent)
    b.send({"cmd": "animation_off"})
    say(muse_c, {"cmd": "aubio_shimmer", "value": 40, "waiting": True})
    check("and after a Stop the glow is back", len(sent) == 1, sent)
    b.send({"cmd": "blink_all"})
    check("a blink holds it only long enough to play out",
          0 < b.waiting_held_until - time.monotonic() <= serial_bridge.WAITING_TIMED_S)
    sent.clear()
    say(muse_c, {"cmd": "aubio_shimmer", "value": 100, "tone": 0.0})
    check("the headband on a head is never held back", len(sent) == 1, sent)
    check("and is marked as worn", sent and json.loads(sent[0]).get("muse") == 1, sent)
    sent.clear()
    say(aubio, {"cmd": "aubio_shimmer", "value": 100, "scale": 0.0})
    say(muse_c, {"cmd": "headband_done"})
    check("the microphone's frames are not the headband's", "muse" not in json.loads(sent[0]), sent)
    check("headband_done reaches the master", sent[-1:] == ['{"cmd": "headband_done"}'], sent)
    muse_c.close()
    aubio.close()


if __name__ == "__main__":
    decode()
    settle()
    absolute()
    fit()
    adapters()
    life()
    contact()
    steady()
    asyncio.run(commands())
    pruning()
    baselines()
    print("ble lifecycle")
    asyncio.run(lifecycle())
    asyncio.run(stability())
    asyncio.run(off_head())
    asyncio.run(recording())
    shutdown()
    bridge_reconnect()
    bridge_holds()
    beats()
    heartbeat()
    music_gate()
    print()
    if failures:
        print(f"{R}{len(failures)} failed{X}: {', '.join(failures)}")
        sys.exit(1)
    print(f"{G}all passed{X}")
