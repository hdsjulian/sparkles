#!/usr/bin/env python3
# Run ON THE MAC, the master plugged into it by USB. Builds the emergency-master
# (the master without the pi: it breathes in waves on its own and wakes the fleet
# at boot), flashes it, and sets its clock from the mac, since the sleep schedule
# runs on it and nothing else will set it now. Then shows what the master says.
#
# usage: python3 flash_emergency_master.py [--port /dev/cu.usbmodemXXXX]
#   the breath's values are build flags of [env:emergency-master] in platformio.ini

import argparse
import glob
import json
import os
import shutil
import subprocess
import sys
import time

try:
    import serial
except ImportError:
    # platformio brings its own python with pyserial
    penv = os.path.expanduser("~/.platformio/penv/bin/python")
    if os.path.exists(penv) and sys.executable != penv:
        os.execv(penv, [penv] + sys.argv)
    sys.exit("pyserial is missing: pip3 install pyserial")

REPO = os.path.dirname(os.path.abspath(__file__))
ENV = "emergency-master"

GREEN = "\033[92m"
RED = "\033[91m"
YELLOW = "\033[93m"
BOLD = "\033[1m"
RESET = "\033[0m"


class Failed(Exception):
    pass


def fail(text):
    raise Failed(text)


def step(text):
    print(f"\n{BOLD}== {text}{RESET}", flush=True)


def note(text):
    print(f"   {text}", flush=True)


def ok(text):
    print(f"   {GREEN}ok{RESET} {text}", flush=True)


def find_port(given):
    if given:
        return given
    ports = sorted(glob.glob("/dev/cu.usbmodem*"))
    if not ports:
        fail("no /dev/cu.usbmodem*: is the master plugged into this mac, with a data cable?")
    if len(ports) > 1:
        fail("more than one board plugged in (" + ", ".join(ports) + "): unplug the others or pass --port")
    return ports[0]


def reset_into_app(port):
    # what compile._dtr_reset does on the pi: an RTS pulse with DTR released, so
    # the chip boots the new firmware instead of staying in the bootloader
    s = serial.Serial()
    s.port = port
    s.baudrate = 115200
    s.dtr = False
    s.rts = False
    s.open()
    time.sleep(0.1)
    s.rts = True
    time.sleep(0.2)
    s.rts = False
    time.sleep(0.1)
    s.close()


def open_when_back(port, timeout=20):
    # the usb serial goes away while the chip resets
    deadline = time.time() + timeout
    while time.time() < deadline:
        try:
            return serial.Serial(port, 115200, timeout=0.5)
        except (serial.SerialException, OSError):
            time.sleep(0.5)
    fail(f"{port} did not come back after the reset: unplug the master and plug it in again")


def main():
    parser = argparse.ArgumentParser(description="Flash the emergency-master from this mac")
    parser.add_argument("--port", help="the master's usb serial, found by itself when it is the only one")
    args = parser.parse_args()

    step("Finding the master")
    port = find_port(args.port)
    ok(port)

    step(f"Building and flashing {ENV}")
    pio = shutil.which("pio") or os.path.expanduser("~/.platformio/penv/bin/pio")
    r = subprocess.run([pio, "run", "-d", REPO, "-e", ENV, "-t", "upload", "--upload-port", port])
    if r.returncode != 0:
        fail("the build or the upload failed, see above. If it never connected: hold BOOT on the "
             "master, tap RESET, let go of BOOT and run this again")
    ok("flashed")

    step("Resetting it into the new firmware")
    time.sleep(1)
    try:
        reset_into_app(port)
        ok("reset")
    except (serial.SerialException, OSError) as e:
        note(f"{YELLOW}no reset ({e}): if nothing below answers, unplug it and plug it in again{RESET}")

    step("Setting its clock from this mac")
    link = open_when_back(port)
    time.sleep(2)   # its setup() waits for the usb serial before it listens
    now = time.localtime()
    cmd = {"cmd": "set_time", "year": now.tm_year, "month": now.tm_mon, "day": now.tm_mday,
           "hours": now.tm_hour, "minutes": now.tm_min, "seconds": now.tm_sec}
    link.write((json.dumps(cmd) + "\n").encode())
    link.write(b'{"cmd":"get_system_info"}\n')
    ok(time.strftime("%d.%m.%Y %H:%M:%S", now))

    step("Listening to it for 15 s")
    info = status = None
    deadline = time.time() + 15
    while time.time() < deadline and not (info and status):
        line = link.readline().decode(errors="replace").strip()
        if not line.startswith("{"):
            continue
        try:
            frame = json.loads(line)
        except ValueError:
            continue
        if frame.get("event") == "system_info":
            info = frame
        elif frame.get("event") == "status":
            status = frame
    link.close()
    if info:
        ok(f"firmware built {info.get('built', '?')}, its clock says {info.get('systemTime', '?')}")
        if info.get("manualMode"):
            note(f"{YELLOW}manual sleep mode is on: the lamps don't sleep at night by themselves{RESET}")
        elif info.get("sleepSet"):
            note(f"the sleep schedule is set: the lamps sleep at night and wake by themselves")
        else:
            note(f"{YELLOW}no sleep schedule: the lamps stay on until their batteries run down{RESET}")
    else:
        note(f"{YELLOW}no system_info from it: if the lamps don't start, unplug it and plug it in again{RESET}")
    if status:
        ok(f"{status.get('active', '?')} lamps awake so far, the rest turn up as it wakes them")

    print(f"\n{GREEN}{BOLD}Done.{RESET} Power it from any USB charger. For its first 10 s it switches every "
          "lamp off; then it wakes them (they turn up within about 5 min) and starts the breath "
          "after 3 min at the latest.", flush=True)
    print("   To switch all lamps off: power it for 5-10 s and unplug it again.", flush=True)
    print("   Its clock keeps going while it has power; unplugged, it falls behind by however long "
          "it was off, and the sleep schedule with it.", flush=True)


if __name__ == "__main__":
    try:
        main()
    except Failed as e:
        print(f"\n{RED}{BOLD}FAILED:{RESET} {e}", flush=True)
        sys.exit(1)
    except KeyboardInterrupt:
        print(f"\n{YELLOW}stopped{RESET}", flush=True)
        sys.exit(130)
