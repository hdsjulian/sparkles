"""
Hardware test for a lamp board on usb: flashes HwTest_Device, checks the
microphone, both LEDs and the 32k crystal, and when the mic and LEDs pass puts
Client_Device back on. A failed crystal is reported but does not hold a board
back, the lamps never use it (docs/adr/0008). Every board gets a report in
hw_reports/.

  python3 hw_test.py --camera list          the cameras ffmpeg can see
  python3 hw_test.py --camera-check 1       one picture to aim by, and whether it sees colour
  python3 hw_test.py --camera 1             test the board on usb, LEDs judged by the camera
  python3 hw_test.py                        the same, LEDs judged by you
  python3 hw_test.py --camera 1 --loop      one board after another

The microphone hears a tone from the mac's speaker, so keep the board near it
and the volume up.
"""
import argparse
import csv
import datetime
import json
import math
import os
import re
import shutil
import statistics
import struct
import subprocess
import sys
import tempfile
import threading
import time
import wave
import zlib

import serial
from serial.tools import list_ports

from upload_client import read_boot_battery, battery_note

HERE = os.path.dirname(os.path.abspath(__file__))
REPORT_DIR = os.path.join(HERE, "hw_reports")
TEST_ENV = "HwTest_Device"
CLIENT_ENV = "Client_Device"
ESPRESSIF_VID = 0x303A
XTAL_HZ = 32768
EYE_DUTY = 80
FAIL_BLINK = "blink 60 0 0 60 0 0"

RESET = "\033[0m"
BOLD = "\033[1m"
RED = "\033[91m"
GREEN = "\033[92m"
YELLOW = "\033[93m"

# name, which of the six duties the firmware takes, the colour channel it should show
LED_STEPS = [
    ("led1 red", 0, 0), ("led1 green", 1, 1), ("led1 blue", 2, 2),
    ("led2 red", 3, 0), ("led2 green", 4, 1), ("led2 blue", 5, 2),
]
CHANNELS = ["red", "green", "blue"]
# the crystal last: if it takes the board down for good, the rest is already measured
TESTS = [("mic", "microphone"), ("leds", "LEDs"), ("xtal", "32k crystal")]
# reported, but a board that fails only these still gets Client_Device, which runs on RC_SLOW
NOT_BLOCKING = {"xtal"}
# what an ESP32 prints when it panics or restarts
CRASH_WORDS = ("Guru Meditation", "abort()", "Backtrace", "rst:0x", "Brownout", "panic", "WDT")


def build(env):
    print(f"Building {env}...")
    result = subprocess.run(["pio", "run", "-e", env], cwd=HERE, capture_output=True, text=True)
    if result.returncode != 0:
        print(result.stdout[-3000:], result.stderr[-3000:])
        sys.exit(f"{RED}Build of {env} failed{RESET}")


def flash(env, port):
    result = subprocess.run(["pio", "run", "-e", env, "-t", "upload", "--upload-port", port],
                            cwd=HERE, capture_output=True, text=True)
    found = re.search(r"MAC: ([0-9a-fA-F:]{17})", result.stdout)
    return result.returncode == 0, found.group(1).lower() if found else None, result.stdout + result.stderr


def git_commit():
    head = subprocess.run(["git", "rev-parse", "--short", "HEAD"], cwd=HERE, capture_output=True, text=True).stdout.strip()
    changes = subprocess.run(["git", "status", "--porcelain", "--untracked-files=no"],
                             cwd=HERE, capture_output=True, text=True).stdout.splitlines()
    dirty = any(not line.endswith(".DS_Store") for line in changes)
    return head + ("-dirty" if dirty else "")


def board_ports():
    return sorted(p.device for p in list_ports.comports() if p.vid == ESPRESSIF_VID)


def wait_for_board(port):
    waiting = False
    while True:
        ports = ([port] if os.path.exists(port) else []) if port else board_ports()
        if ports:
            if len(ports) > 1:
                print(f"{YELLOW}{len(ports)} boards on usb, testing {ports[0]}; --port picks another{RESET}")
            return ports[0]
        if not waiting:
            print("Waiting for a board on usb...")
            waiting = True
        time.sleep(0.5)


def wait_for_unplug(port):
    print("Unplug the board, then plug in the next one.\n")
    while os.path.exists(port):
        time.sleep(0.5)


def parse_fields(reply):
    return dict(f.split("=", 1) for f in reply.split()[1:] if "=" in f)


class BoardStopped(TimeoutError):
    # the board crashed, restarted, hung or dropped off usb in the middle of a command
    def __init__(self, message, heard):
        super().__init__(message)
        self.heard = heard


class Board:
    # HwTest_Device: one command a line, and the answer starts with the command's name
    def __init__(self, port):
        self.port = port
        self.ser = None
        self.pending = b""
        self.heard = []

    def connect(self, timeout=20):
        deadline = time.time() + timeout
        while time.time() < deadline:
            try:
                if self.ser is None:
                    self.ser = serial.Serial(self.port, 115200, timeout=0.2)
                return parse_fields(self.command("info", timeout=1.5))
            except TimeoutError:
                pass
            except (serial.SerialException, OSError):
                self.close()
                time.sleep(0.5)
        raise TimeoutError(f"the test firmware on {self.port} never answered")

    def close(self):
        if self.ser is not None:
            try:
                self.ser.close()
            except (serial.SerialException, OSError):
                pass
        self.ser = None

    def reset(self):
        # esptool's hard reset for the S3's own usb port, which reaches a hung chip too
        try:
            if self.ser is None:
                self.ser = serial.Serial(self.port, 115200, timeout=0.2)
            self.ser.dtr = False
            self.ser.rts = True
            time.sleep(0.2)
            self.ser.rts = False
        except (serial.SerialException, OSError):
            self.close()

    def recover(self):
        # a crashed board restarts by itself and says why, a hung one needs the reset
        try:
            return self.connect(timeout=6), False
        except TimeoutError:
            pass
        self.reset()
        return self.connect(timeout=20), True

    def read_line(self, deadline):
        try:
            while time.time() < deadline:
                self.pending += self.ser.readline()
                if self.pending.endswith(b"\n"):
                    line, self.pending = self.pending, b""
                    return line.decode(errors="replace").strip()
        except (serial.SerialException, OSError) as e:
            self.close()
            raise BoardStopped(f"the board dropped off usb ({e})", self.heard)
        return None

    def command(self, line, timeout=5):
        name = line.split()[0]
        self.heard = []
        try:
            self.ser.reset_input_buffer()
            self.ser.write((line + "\n").encode())
        except (serial.SerialException, OSError) as e:
            self.close()
            raise BoardStopped(f"the board dropped off usb ({e})", self.heard)
        self.pending = b""
        deadline = time.time() + timeout
        while True:
            reply = self.read_line(deadline)
            if reply is None:
                raise BoardStopped(f"no answer to '{line}' within {timeout:g} s", self.heard)
            if reply == name or reply.startswith(name + " "):
                return reply
            if reply.startswith("error "):
                raise RuntimeError(reply)
            if reply:
                self.heard.append(reply)
            if reply == "hwtest ready":
                raise BoardStopped(f"the board restarted during '{line}'", self.heard)

    def leds(self, duties):
        self.command("led " + " ".join(str(d) for d in duties))

    def record(self, ms):
        # raw ADC samples of the mic and the rate they were really taken at
        header = parse_fields(self.command(f"mic {ms}", timeout=ms / 1000 + 5))
        n, span = int(header["n"]), int(header["us"])
        samples = []
        deadline = time.time() + 10
        while True:
            line = self.read_line(deadline)
            if line is None:
                raise BoardStopped("the mic recording stopped halfway", self.heard)
            if line == "mic end":
                break
            samples += [int(line[i:i + 3], 16) for i in range(0, len(line), 3)]
        if len(samples) != n:
            raise RuntimeError(f"the mic sent {len(samples)} of {n} samples")
        return samples, (n - 1) * 1e6 / span


def test_xtal(board, args):
    fields = parse_fields(board.command(f"xtal {args.xtal_ms}", timeout=args.xtal_ms / 1000 + 5))
    startup = int(fields["startup"])
    cals = [int(c) for c in fields.get("cal", "").split(",") if c]
    result = {"startup_ms": startup if startup >= 0 else None, "readings": len(cals), "stalled": cals.count(0)}
    if startup < 0:
        result.update(passed=False, summary="does not oscillate within 2 s")
        return result
    # each reading is the crystal's period in us, Q13.19, timed against the 40 MHz crystal
    ppm = [(1e6 * (1 << 19) / c / XTAL_HZ - 1) * 1e6 for c in cals if c]
    if not ppm:
        result.update(passed=False, summary=f"started after {startup} ms, then stalled in every reading")
        return result
    mean = sum(ppm) / len(ppm)
    spread = max(ppm) - min(ppm)
    hz = XTAL_HZ * (1 + mean / 1e6)
    result.update(hz=round(hz, 3), ppm=round(mean, 1), spread_ppm=round(spread, 1))
    problems = []
    if result["stalled"]:
        problems.append(f"stalled in {result['stalled']} of {len(cals)} readings")
    if abs(mean) > args.xtal_ppm:
        problems.append(f"{mean:+.0f} ppm off {XTAL_HZ} Hz")
    if spread > args.xtal_spread:
        problems.append(f"wanders by {spread:.0f} ppm")
    result["passed"] = not problems
    result["summary"] = "; ".join(problems) if problems else \
        f"{hz:.2f} Hz ({mean:+.1f} ppm), steady to {spread:.1f} ppm, started in {startup} ms"
    return result


def tone_level(samples, rate, hz):
    # amplitude of one frequency in ADC counts; the Hann window keeps the rest from leaking in
    n = len(samples)
    mean = sum(samples) / n
    step = 2 * math.pi * hz / rate
    re_sum = im_sum = weights = 0.0
    for i, s in enumerate(samples):
        w = 0.5 - 0.5 * math.cos(2 * math.pi * i / (n - 1))
        re_sum += (s - mean) * w * math.cos(step * i)
        im_sum += (s - mean) * w * math.sin(step * i)
        weights += w
    return 2 * math.hypot(re_sum, im_sum) / weights


def ac_rms(samples):
    mean = sum(samples) / len(samples)
    return math.sqrt(sum((s - mean) ** 2 for s in samples) / len(samples))


def write_tone(path, hz, seconds, rate=44100):
    total = int(seconds * rate)
    edge = 0.02 * rate
    frames = b"".join(struct.pack("<h", int(20000 * min(1, i / edge, (total - i) / edge) * math.sin(2 * math.pi * hz * i / rate)))
                      for i in range(total))
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(frames)


def write_recording(path, samples, rate):
    mean = sum(samples) / len(samples)
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(int(round(rate)))
        w.writeframes(b"".join(struct.pack("<h", max(-32768, min(32767, int((s - mean) * 16)))) for s in samples))


def mac_volume():
    out = subprocess.run(["osascript", "-e", "get volume settings"], capture_output=True, text=True).stdout
    found = re.search(r"output volume:(\d+)", out)
    return int(found.group(1)) if found else None, "output muted:true" in out


def test_mic(board, args, folder):
    volume, muted = mac_volume()
    if muted or (volume is not None and volume < 30):
        print(f"{YELLOW}  the mac's volume is {'muted' if muted else f'at {volume}%'}, the board may not hear the tone{RESET}")
    ms = min(args.mic_ms, 2000)
    silence, rate = board.record(ms)
    tone_path = os.path.join(tempfile.gettempdir(), f"hw_test_{args.tone}hz.wav")
    write_tone(tone_path, args.tone, ms / 1000 + 2)
    player = subprocess.Popen(["afplay", tone_path])
    try:
        time.sleep(0.7)
        tone, tone_rate = board.record(ms)
    finally:
        player.terminate()
        player.wait()
    write_recording(os.path.join(folder, "mic-silence.wav"), silence, rate)
    write_recording(os.path.join(folder, "mic-tone.wav"), tone, tone_rate)

    bias = sum(silence) / len(silence)
    quiet = tone_level(silence, rate, args.tone)
    loud = tone_level(tone, tone_rate, args.tone)
    rise = 20 * math.log10(max(loud, 0.01) / max(quiet, 0.01))
    result = {"bias": round(bias), "noise_rms": round(ac_rms(silence), 2), "tone_hz": args.tone,
              "silence_level": round(quiet, 2), "tone_level": round(loud, 2), "rise_db": round(rise, 1),
              "tone_min": min(tone), "tone_max": max(tone), "sample_rate": round(rate), "mac_volume": volume}
    problems = []
    if bias < 50 or bias > 4045:
        problems.append(f"sits on a rail, {bias:.0f} of 4095")
    if rise < args.mic_db:
        problems.append(f"the tone stands only {rise:.1f} dB over silence, {args.mic_db:g} wanted")
    result["passed"] = not problems
    result["summary"] = "; ".join(problems) if problems else \
        f"{args.tone} Hz tone {rise:.1f} dB over silence ({loud:.1f} counts), bias {bias:.0f}, noise {result['noise_rms']} rms"
    return result


class Camera:
    # ffmpeg keeps the camera open and streams small frames, so its exposure settles once
    def __init__(self, device, fps, width=320, height=240):
        self.width, self.height = width, height
        self.frame = None
        self.lock = threading.Lock()
        fit = f"scale={width}:{height}:force_original_aspect_ratio=decrease,pad={width}:{height}:(ow-iw)/2:(oh-ih)/2"
        self.proc = subprocess.Popen(
            ["ffmpeg", "-hide_banner", "-loglevel", "error", "-f", "avfoundation", "-framerate", str(fps),
             "-i", f"{device}:none", "-vf", f"fps=10,{fit}", "-pix_fmt", "rgb24",
             "-f", "rawvideo", "-flush_packets", "1", "-"],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        threading.Thread(target=self.read_frames, daemon=True).start()

    def read_frames(self):
        size = self.width * self.height * 3
        while True:
            data = self.proc.stdout.read(size)
            if len(data) < size:
                return
            with self.lock:
                self.frame = (time.monotonic(), data)

    def grab(self, after, timeout=5):
        # the first frame that arrived after the given moment
        deadline = after + timeout
        while time.monotonic() < deadline:
            with self.lock:
                frame = self.frame
            if frame and frame[0] >= after:
                return frame[1]
            if self.proc.poll() is not None:
                break
            time.sleep(0.02)
        if self.proc.poll() is None:
            # opened but silent is how macOS holds a camera the app has no permission for
            raise RuntimeError("the camera sent no picture. If no prompt showed up, allow the app this runs in "
                               "under System Settings > Privacy & Security > Camera, then quit and reopen it")
        error = self.proc.stderr.read().decode(errors="replace").strip()
        raise RuntimeError("the camera sent no picture" + (f": {error[-600:]}" if error else ""))

    def close(self):
        self.proc.terminate()
        try:
            self.proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def colourfulness(frame):
    # how far a picture is from grey, a black and white camera sends r = g = b
    total = count = 0
    for i in range(0, len(frame) - 2, 21):
        total += abs(frame[i] - frame[i + 1]) + abs(frame[i + 1] - frame[i + 2])
        count += 1
    return total / count


def lit_spot(off, on, width, threshold):
    # the pixels that got brighter when one LED channel came on: how many, where, what colour
    count = sx = sy = 0
    gain = [0, 0, 0]
    for i in range(0, len(on), 3):
        dr, dg, db = on[i] - off[i], on[i + 1] - off[i + 1], on[i + 2] - off[i + 2]
        if dr + dg + db > threshold:
            count += 1
            p = i // 3
            sx += p % width
            sy += p // width
            gain[0] += max(dr, 0)
            gain[1] += max(dg, 0)
            gain[2] += max(db, 0)
    if not count:
        return {"pixels": 0}
    total = sum(gain) or 1
    return {"pixels": count, "x": round(sx / count, 1), "y": round(sy / count, 1),
            "colour": [round(g / total, 2) for g in gain]}


def save_png(path, width, height, rgb):
    rows = b"".join(b"\x00" + rgb[y * width * 3:(y + 1) * width * 3] for y in range(height))

    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))

    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def test_leds_camera(board, camera, args, folder):
    off = [0] * 6
    board.leds(off)
    baseline = camera.grab(time.monotonic() + 1.0)
    save_png(os.path.join(folder, "leds-off.png"), camera.width, camera.height, baseline)
    mono = colourfulness(baseline) < 3
    if mono:
        print(f"{YELLOW}  the camera sees grey, so only that each channel lights gets checked, not its colour{RESET}")
    steps = []
    for name, index, channel in LED_STEPS:
        board.leds(off)
        dark = camera.grab(time.monotonic() + args.led_settle)
        duties = [0] * 6
        duties[index] = args.led_duty
        board.leds(duties)
        lit = camera.grab(time.monotonic() + args.led_settle)
        save_png(os.path.join(folder, name.replace(" ", "-") + ".png"), camera.width, camera.height, lit)
        spot = lit_spot(dark, lit, camera.width, args.led_threshold)
        problems = []
        if spot["pixels"] < args.led_pixels:
            problems.append("no light seen" if not spot["pixels"] else f"only {spot['pixels']} pixels lit")
        elif not mono:
            shown = spot["colour"].index(max(spot["colour"]))
            if shown != channel:
                problems.append(f"looks {CHANNELS[shown]}")
        steps.append({"step": name, **spot, "problems": problems})
    board.leds(off)

    # with the two LEDs apart in the picture, every channel has to light at its own LED
    def centre(rows):
        seen = [s for s in rows if s["pixels"] >= args.led_pixels]
        if not seen:
            return None
        return statistics.median(s["x"] for s in seen), statistics.median(s["y"] for s in seen)

    led1, led2 = centre(steps[:3]), centre(steps[3:])
    apart = math.dist(led1, led2) if led1 and led2 else None
    if apart is not None and apart >= args.led_apart:
        for i, s in enumerate(steps):
            if s["pixels"] >= args.led_pixels:
                own, other = (led1, led2) if i < 3 else (led2, led1)
                if math.dist((s["x"], s["y"]), other) < math.dist((s["x"], s["y"]), own):
                    s["problems"].append("lights the other LED")

    for s in steps:
        s["passed"] = not s["problems"]
        detail = f"{s['pixels']} px" + (f", rgb {s['colour']}" if "colour" in s else "")
        mark = f"{GREEN}✔{RESET}" if s["passed"] else f"{RED}✘ {', '.join(s['problems'])}{RESET}"
        print(f"    {s['step']:<11} {mark}  {detail}")
    failed = [f"{s['step']} {', '.join(s['problems'])}" for s in steps if not s["passed"]]
    where = f", the LEDs {apart:.0f} px apart" if apart is not None else ""
    return {"passed": not failed, "by": "camera", "monochrome": mono, "apart_px": round(apart, 1) if apart else None,
            "steps": steps,
            "summary": "; ".join(failed) if failed else
            ("all six channels light" + ("" if mono else " in their colour") + where)}


def test_leds_by_eye(board):
    print("  Enter if it is right, n if not")
    steps = []
    for name, index, channel in LED_STEPS:
        duties = [0] * 6
        duties[index] = EYE_DUTY
        board.leds(duties)
        answer = input(f"    {name}: only LED {name[3]} glows, {CHANNELS[channel]}? [Y/n] ").strip().lower()
        steps.append({"step": name, "passed": answer in ("", "y", "yes")})
    board.leds([0] * 6)
    failed = [s["step"] for s in steps if not s["passed"]]
    return {"passed": not failed, "by": "eye", "steps": steps,
            "summary": "wrong: " + ", ".join(failed) if failed else "all six channels light in their colour"}


def show_result(label, result):
    mark = f"{GREEN}✔" if result["passed"] else f"{RED}✘"
    print(f"  {mark} {label}: {result['summary']}{RESET}")


def write_report(folder, report):
    with open(os.path.join(folder, "report.json"), "w") as f:
        json.dump(report, f, indent=2)

    info = report.get("board", {})
    lines = [f"# {report['mac']}  {report['verdict']}", "",
             f"{report['time'].replace('T', ' ')}, port {report['port']}, firmware {report['commit']}", ""]
    if info:
        lines += [f"Chip rev {info.get('rev')}, {int(info.get('flash', 0)) // 1048576} MB flash, "
                  f"battery {info.get('battery')} V, reset reason {info.get('reset')}", ""]
    if "error" in report:
        lines += [f"**Stopped:** {report['error']}", ""]
    lines += ["| test | result | details |", "|---|---|---|"]
    for key, label in TESTS:
        if key in report["tests"]:
            t = report["tests"][key]
            lines.append(f"| {label} | {'pass' if t['passed'] else '**FAIL**'} | {t['summary']} |")
        elif key in report["skipped"]:
            lines.append(f"| {label} | skipped | |")
    client = report.get("client")
    if client:
        lines += ["", f"{CLIENT_ENV}: " + ("flashed" if client["flashed"] else "**flash failed**")
                  + (f", booted with the battery at {client['battery_v']} V ({client['battery_pct']}%)" if client.get("battery_v") else "")]
    leds = report["tests"].get("leds", {})
    if leds.get("by") == "camera":
        lines += ["", "## LEDs", "", "![off](leds-off.png)"]
        lines += [f"![{s['step']}]({s['step'].replace(' ', '-')}.png)" for s in leds["steps"]]
    if "rise_db" in report["tests"].get("mic", {}):
        lines += ["", "Mic recordings: [silence](mic-silence.wav), [tone](mic-tone.wav)"]
    for key, label in TESTS:
        t = report["tests"].get(key, {})
        if t.get("crashed"):
            lines += ["", f"## What the board said when the {label} test took it down", "", "```"]
            lines += t["heard"] or ["(nothing)"]
            lines += ["```"]
    with open(os.path.join(folder, "report.md"), "w") as f:
        f.write("\n".join(lines) + "\n")

    summary = os.path.join(REPORT_DIR, "summary.csv")
    new = not os.path.exists(summary)
    tests = report["tests"]
    with open(summary, "a", newline="") as f:
        out = csv.writer(f)
        if new:
            out.writerow(["time", "mac", "verdict", "battery_v", "xtal_ppm", "xtal_spread_ppm", "mic_rise_db",
                          "mic_bias", "leds", "problems", "commit", "report"])
        problems = [f"{label}: {tests[k]['summary']}" for k, label in TESTS if k in tests and not tests[k]["passed"]]
        if "error" in report:
            problems.append(report["error"])
        out.writerow([report["time"], report["mac"], report["verdict"], info.get("battery", ""),
                      tests.get("xtal", {}).get("ppm", ""), tests.get("xtal", {}).get("spread_ppm", ""),
                      tests.get("mic", {}).get("rise_db", ""), tests.get("mic", {}).get("bias", ""),
                      "pass" if tests.get("leds", {}).get("passed") else ("fail" if "leds" in tests else ""),
                      " | ".join(problems), report["commit"], os.path.relpath(folder, REPORT_DIR)])


def crash_result(board, label, stopped):
    # the test failed by taking the board down; bring it back so the other tests still run
    result = {"passed": False, "crashed": True, "what": str(stopped), "heard": stopped.heard[-30:]}
    crash = [line for line in stopped.heard if any(w in line for w in CRASH_WORDS)]
    detail = f": {crash[0]}" if crash else ""
    try:
        info, was_reset = board.recover()
    except TimeoutError:
        result["lost"] = True
        result["summary"] = f"{stopped}{detail}, and the board never came back"
        return result
    result["reset"] = info.get("reset")
    if was_reset:
        result["summary"] = f"the board hung ({stopped}), back after a reset over usb"
    else:
        result["summary"] = f"the board crashed, reset reason {info.get('reset')}{detail}"
    return result


def test_board(port, args, camera):
    started = datetime.datetime.now()
    report = {"time": started.isoformat(timespec="seconds"), "port": port, "commit": git_commit(),
              "mac": None, "skipped": sorted(args.skip), "tests": {}}
    print(f"{BOLD}Flashing {TEST_ENV} on {port}...{RESET}")
    ok, mac, output = flash(TEST_ENV, port)
    report["mac"] = mac or "unknown"
    folder = os.path.join(REPORT_DIR, f"{started:%Y%m%d-%H%M%S}_{report['mac'].replace(':', '')}")
    os.makedirs(folder, exist_ok=True)
    if not ok:
        fatal = re.findall(r"A fatal error occurred: (.+)", output)
        last = output.strip().splitlines()[-1] if output.strip() else "no output"
        report["error"] = f"flashing {TEST_ENV} failed: {fatal[-1] if fatal else last}"
        report["verdict"] = "FLASH FAILED"
        write_report(folder, report)
        print(f"{RED}Upload failed:{RESET}\n{output[-2000:]}")
        print(f"{RED}{BOLD}FLASH FAILED{RESET}  {report['mac']}  report in {os.path.relpath(folder, HERE)}/report.md")
        return False

    board = Board(port)
    tests = report["tests"]
    runs = {
        "mic": (f"microphone, silence and then a {args.tone} Hz tone from the mac...",
                lambda: test_mic(board, args, folder)),
        "leds": ("LEDs, one channel at a time...",
                 lambda: test_leds_camera(board, camera, args, folder) if camera else test_leds_by_eye(board)),
        "xtal": ("32k crystal...", lambda: test_xtal(board, args)),
    }
    try:
        info = board.connect()
        report["mac"] = info.get("mac", report["mac"])
        report["board"] = {k: info.get(k) for k in ("rev", "flash", "psram", "battery", "reset")}
        print(f"{BOLD}{report['mac']}{RESET}  chip rev {info.get('rev')}, battery {info.get('battery')} V")
        for key, label in TESTS:
            if key in args.skip:
                continue
            intro, run = runs[key]
            print(f"  {intro}")
            try:
                tests[key] = run()
            except BoardStopped as e:
                tests[key] = crash_result(board, label, e)
            show_result(label, tests[key])
            if tests[key].get("lost"):
                if key in NOT_BLOCKING:
                    break
                raise TimeoutError(f"the board never came back after the {label} test")
    except (TimeoutError, RuntimeError, serial.SerialException, OSError) as e:
        report["error"] = str(e)
        print(f"  {RED}✘ stopped: {e}{RESET}")

    passed = "error" not in report and all(t["passed"] for k, t in tests.items() if k not in NOT_BLOCKING)
    noted = [label for k, label in TESTS if k in NOT_BLOCKING and k in tests and not tests[k]["passed"]]
    if passed:
        board.close()
        if noted:
            print(f"{YELLOW}  the {', '.join(noted)} failed, which the lamps do not use, so {CLIENT_ENV} goes on anyway{RESET}")
        print(f"Flashing {CLIENT_ENV}...")
        ok, _, output = flash(CLIENT_ENV, port)
        report["client"] = {"flashed": ok}
        if ok:
            battery = read_boot_battery(port)
            print(f"  {battery_note(battery)}")
            if battery:
                report["client"].update(battery_v=battery[0], battery_pct=battery[1])
        else:
            print(f"{RED}Upload of {CLIENT_ENV} failed:{RESET}\n{output[-2000:]}")
        report["verdict"] = ", ".join(["PASS"] + [f"{label} failed" for label in noted]
                                      + ([] if ok else ["client flash failed"]))
    else:
        try:
            if board.ser is not None:
                board.command(FAIL_BLINK)
        except (TimeoutError, RuntimeError, serial.SerialException, OSError):
            pass
        board.close()
        report["verdict"] = "ERROR" if "error" in report else "FAIL"

    write_report(folder, report)
    colour = GREEN if report["verdict"] == "PASS" else YELLOW if passed else RED
    print(f"{colour}{BOLD}{report['verdict']}{RESET}  {report['mac']}  report in {os.path.relpath(folder, HERE)}/report.md")
    if not passed:
        print(f"  the test firmware stays on and blinks red; {CLIENT_ENV} goes back with upload_client.py")
    return passed


def list_cameras():
    out = subprocess.run(["ffmpeg", "-hide_banner", "-f", "avfoundation", "-list_devices", "true", "-i", ""],
                         capture_output=True, text=True).stderr
    for line in out.splitlines():
        if "audio devices" in line:
            break
        found = re.search(r"\] \[(\d+)\] (.+)$", line)
        if found and not found.group(2).startswith("Capture screen"):
            print(f"  {found.group(1)}  {found.group(2)}")


def camera_check(device, fps):
    camera = Camera(device, fps, 640, 480)
    try:
        frame = camera.grab(time.monotonic() + 2, timeout=10)
    finally:
        camera.close()
    os.makedirs(REPORT_DIR, exist_ok=True)
    path = os.path.join(REPORT_DIR, "camera-check.png")
    save_png(path, 640, 480, frame)
    colour = colourfulness(frame)
    print(f"Saved {os.path.relpath(path, HERE)}")
    if colour >= 3:
        print(f"The camera sees colour ({colour:.1f}), so the LEDs' colours get checked too.")
    else:
        print(f"The picture is grey ({colour:.1f}), as from a black and white camera or one in night mode: "
              "the test still sees each channel light, but not its colour. More light on the board may switch it to colour.")
    subprocess.run(["open", path])


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--port", help="the board's serial port, by default the first Espressif one on usb")
    parser.add_argument("--loop", action="store_true", help="test one board after another until Ctrl-C")
    parser.add_argument("--camera", metavar="DEVICE", help="judge the LEDs by this camera, index or name from '--camera list'")
    parser.add_argument("--camera-check", metavar="DEVICE", help="save one picture to aim the camera by, and stop")
    parser.add_argument("--camera-fps", type=int, default=30, help="a frame rate the camera supports (default 30)")
    parser.add_argument("--skip", default="", help="tests to leave out, comma separated: mic, leds, xtal")
    parser.add_argument("--no-compile", action="store_true", help="flash the last builds")
    parser.add_argument("--xtal-ms", type=int, default=3000, help="how long to time the 32k crystal (default 3000)")
    parser.add_argument("--xtal-ppm", type=float, default=500, help="how far off 32768 Hz it may run (default 500 ppm)")
    parser.add_argument("--xtal-spread", type=float, default=50, help="how much it may wander between readings (default 50 ppm)")
    parser.add_argument("--tone", type=int, default=1500, help="the tone the mac plays, Hz (default 1500)")
    parser.add_argument("--mic-ms", type=int, default=1000, help="length of each mic recording, at most 2000 (default 1000)")
    parser.add_argument("--mic-db", type=float, default=12, help="how far the tone has to stand over silence (default 12 dB)")
    parser.add_argument("--led-duty", type=int, default=40, help="LED brightness for the camera, 0-255 (default 40)")
    parser.add_argument("--led-settle", type=float, default=0.6, help="seconds the camera gets after each change (default 0.6)")
    parser.add_argument("--led-threshold", type=int, default=60, help="how much brighter a pixel must get to count as lit, r+g+b (default 60)")
    parser.add_argument("--led-pixels", type=int, default=15, help="lit pixels a channel needs to count as working (default 15)")
    parser.add_argument("--led-apart", type=float, default=20, help="pixels between the LEDs before each must light at its own (default 20)")
    args = parser.parse_args()
    args.skip = {s.strip() for s in args.skip.split(",") if s.strip()}
    unknown = args.skip - {k for k, _ in TESTS}
    if unknown:
        parser.error(f"unknown test {', '.join(unknown)}, the tests are mic, leds, xtal")

    if (args.camera or args.camera_check) and not shutil.which("ffmpeg"):
        sys.exit("The camera needs ffmpeg: brew install ffmpeg")
    if args.camera == "list":
        list_cameras()
        return
    if args.camera_check:
        try:
            camera_check(args.camera_check, args.camera_fps)
        except RuntimeError as e:
            sys.exit(f"{RED}{e}{RESET}")
        return

    if not args.no_compile:
        build(TEST_ENV)
        build(CLIENT_ENV)

    camera = None
    if args.camera and "leds" not in args.skip:
        camera = Camera(args.camera, args.camera_fps)
        try:
            camera.grab(time.monotonic(), timeout=10)  # fails here, not halfway through a board
        except RuntimeError as e:
            camera.close()
            sys.exit(f"{RED}{e}{RESET}")
    os.makedirs(REPORT_DIR, exist_ok=True)
    tested = passed = 0
    try:
        while True:
            port = wait_for_board(args.port)
            tested += 1
            passed += test_board(port, args, camera)
            if not args.loop:
                break
            print(f"{passed} of {tested} boards passed")
            wait_for_unplug(port)
    except KeyboardInterrupt:
        print()
    finally:
        if camera:
            camera.close()
    if args.loop:
        print(f"{passed} of {tested} boards passed, the list is in hw_reports/summary.csv")


if __name__ == "__main__":
    main()
