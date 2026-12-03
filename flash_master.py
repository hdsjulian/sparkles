#!/usr/bin/env python3
# Run ON THE MAC, on the Sparkles wifi. Copies a master build to the pi and
# flashes it there, saying what it does at every step so a failure shows where.
# The sparkles service is started again whatever happens.
#
# usage: [PI_MODEL=pi5] python3 flash_master.py [firmware dir] [--host 10.42.0.1]
#   the firmware dir defaults to ~/sparkles-field/master-fw and holds
#   bootloader.bin, partitions.bin, boot_app0.bin and firmware.bin
#   PI_MODEL is zero2w (the default) or pi5, as for push_to_pi.sh

import argparse
import hashlib
import http.cookiejar
import json
import os
import shutil
import socket
import subprocess
import sys
import time
import urllib.error
import urllib.request

PI_USER = "julian"
PI_PASS = os.environ.get("PI_PASS", "raspi")
ADMIN_PASS = os.environ.get("ADMIN_PASS", "admin")
HOSTS = ["sparkles.local", "10.42.0.1"]
PI_PYTHON = "/home/julian/myenv/bin/python3"
PI_MODEL = os.environ.get("PI_MODEL", "zero2w")
# the Zero has esptool in its venv, the Pi 5 the one PlatformIO brought
ESPTOOL = {"zero2w": "-m esptool",
           "pi5": "/home/julian/.platformio/packages/tool-esptoolpy/esptool.py"}.get(PI_MODEL)
REMOTE_DIR = "/tmp/master-fw"
IMAGES = [("0x0000", "bootloader.bin"), ("0x8000", "partitions.bin"),
          ("0xe000", "boot_app0.bin"), ("0x10000", "firmware.bin")]

GREEN = "\033[92m"
RED = "\033[91m"
YELLOW = "\033[93m"
BOLD = "\033[1m"
RESET = "\033[0m"

SSH_OPTS = ["-o", "ConnectTimeout=10", "-o", "StrictHostKeyChecking=accept-new"]
# sshpass prints nothing when it gives up, only its exit code tells why
SSHPASS_CODES = {
    5: "the pi turned the password down (set PI_PASS)",
    6: "ssh wanted the pi's host key confirmed: run ssh julian@<pi> once by hand",
}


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


def with_password():
    return ["sshpass", "-p", PI_PASS] if shutil.which("sshpass") else []


def remote(host, command, timeout, capture=False, tty=False):
    """Runs a command on the pi and gives back its exit code and, if captured,
    its output; otherwise the output goes straight to this terminal."""
    args = with_password() + ["ssh"] + SSH_OPTS + (["-tt"] if tty else []) + [f"{PI_USER}@{host}", command]
    try:
        r = subprocess.run(args, timeout=timeout, capture_output=capture, text=True)
    except subprocess.TimeoutExpired:
        fail(f"no answer within {timeout} s from: {command}")
    if r.returncode == 255:
        fail("ssh could not get through" + (f": {r.stderr.strip()}" if capture else ", see above"))
    return r.returncode, r.stdout if capture else ""


def find_pi(hosts):
    for h in hosts:
        try:
            ip = socket.gethostbyname(h)
        except OSError as e:
            note(f"{h}: name not found ({e})")
            continue
        try:
            socket.create_connection((ip, 22), timeout=5).close()
        except OSError as e:
            note(f"{h} = {ip}: ssh not answering ({e})")
            continue
        ok(f"{h} = {ip} answers on ssh")
        return ip
    fail("no pi. Is this mac on the Sparkles wifi, and the pi switched on?")


def flash(ip, port):
    step("Stopping the sparkles service, it holds the master's port")
    t = time.time()
    code, _ = remote(ip, f"echo {PI_PASS} | sudo -S -p '' systemctl stop sparkles", 150)
    if code != 0:
        fail(f"systemctl stop ended with {code}")
    ok(f"stopped after {time.time() - t:.0f} s")

    _, out = remote(ip, f'pids=$(fuser {port} 2>/dev/null); [ -z "$pids" ] || '
                        f'ps -o pid,args -p "$(echo $pids | tr " " ",")"', 30, capture=True)
    if out.strip():
        note(out.rstrip())
        fail(f"something else still holds {port}, see above")
    ok(f"{port} is free")

    step(f"Flashing the master through {port}")
    command = (f"cd {REMOTE_DIR} && {PI_PYTHON} -u {ESPTOOL} --chip esp32s3 --port {port} --baud 921600 "
               "--before default_reset --after hard_reset write_flash -z --flash_mode dio --flash_freq 80m "
               "--flash_size detect " + " ".join(f"{a} {n}" for a, n in IMAGES))
    code, _ = remote(ip, command, 240, tty=True)
    if code != 0:
        fail(f"esptool ended with {code}. If it never connected: hold BOOT on the master, "
             "tap RESET, let go of BOOT and run this again")
    ok("flashed")

    step("Resetting the master into the new firmware")
    code, _ = remote(ip, f"cd ~/sparkles/sparkles-api && {PI_PYTHON} -c "
                         f"'import compile; compile._dtr_reset(\"{port}\")'", 30)
    if code == 0:
        ok("reset")
    else:
        note(f"{YELLOW}the reset ended with {code}; if the master stays quiet, replug its USB{RESET}")


def wait_for_master(ip):
    step("Waiting for the master to talk to the pi")
    web = urllib.request.build_opener(urllib.request.HTTPCookieProcessor(http.cookiejar.CookieJar()))
    login = urllib.request.Request(f"http://{ip}/api/login", headers={"Content-Type": "application/json"},
                                   data=json.dumps({"username": "admin", "password": ADMIN_PASS}).encode())
    logged_in = False
    last = None
    deadline = time.time() + 120
    while True:
        talking = False
        try:
            if not logged_in:
                web.open(login, timeout=5)
                logged_in = True
            status = json.load(web.open(f"http://{ip}/serial-status", timeout=5))
            talking = status["connected"] and status["lastFrameAge"] is not None
            if not status["connected"]:
                state = "the api is up, the master's port not open yet"
            elif not talking:
                state = "port open, no line from the master yet"
            else:
                state = f"the master's last line came {status['lastFrameAge']} s ago"
        except urllib.error.HTTPError as e:
            if e.code == 401:
                fail("the web ui turned admin's password down (set ADMIN_PASS)")
            state = f"the api answers {e.code}"
        except (OSError, ValueError) as e:
            state = f"the api is not up yet ({getattr(e, 'reason', e)})"
        if state != last:
            note(state)
            last = state
        if talking:
            break
        if time.time() > deadline:
            fail("the master did not talk within two minutes. Replug its USB, or run this again")
        time.sleep(2)
    ok("the master is talking")

    try:
        built = json.load(web.open(f"http://{ip}/getSystemInfo", timeout=10)).get("built")
        if built:
            ok(f"the master's firmware was built {built}")
        else:
            note(f"{YELLOW}the master does not say when its firmware was built: still the old one?{RESET}")
    except (OSError, ValueError) as e:
        note(f"{YELLOW}no build date from the master: {e}{RESET}")

    step("Asking the master for its lamps")
    try:
        boards = json.load(web.open(f"http://{ip}/getAddressList", timeout=15)).get("addresses", [])
        measured = [b for b in boards if (b.get("distance") or 0) > 0]
        ok(f"{len(boards)} lamps in its list, {len(measured)} of them with a distance")
    except (OSError, ValueError) as e:
        note(f"{YELLOW}no list: {e}{RESET}")


def main():
    parser = argparse.ArgumentParser(description="Flash the master on the pi with a build from this mac")
    parser.add_argument("firmware", nargs="?", default="~/sparkles-field/master-fw")
    parser.add_argument("--host", help="the pi; sparkles.local, then 10.42.0.1 if not given")
    args = parser.parse_args()
    if ESPTOOL is None:
        sys.exit(f"PI_MODEL has to be zero2w or pi5, not {PI_MODEL}")
    fw = os.path.expanduser(args.firmware)

    step(f"Firmware in {fw}")
    sums = {}
    for addr, name in IMAGES:
        path = os.path.join(fw, name)
        if not os.path.isfile(path):
            fail(f"{path} is missing")
        with open(path, "rb") as f:
            sums[name] = hashlib.md5(f.read()).hexdigest()
        note(f"{name:15} {os.path.getsize(path):>8} bytes  at {addr}")
    built = time.strftime("%d.%m. %H:%M", time.localtime(os.path.getmtime(os.path.join(fw, "firmware.bin"))))
    ok(f"all four there, firmware.bin built {built}")

    step("Finding the pi")
    ip = find_pi([args.host.split("@")[-1]] if args.host else HOSTS)
    if not with_password():
        note(f"{YELLOW}no sshpass on this mac: type {PI_PASS} whenever ssh asks for a password{RESET}")

    step("Logging in")
    code, _ = remote(ip, "echo logged in as $(whoami) on $(hostname), $(uptime -p)", 30)
    if code in SSHPASS_CODES and with_password():
        fail(SSHPASS_CODES[code])
    if code != 0:
        fail(f"ssh ended with {code}")

    step(f"Copying the firmware to {REMOTE_DIR} on the pi")
    remote(ip, f"mkdir -p {REMOTE_DIR}", 30)
    scp = with_password() + ["scp"] + SSH_OPTS + [os.path.join(fw, n) for _, n in IMAGES] + [f"{PI_USER}@{ip}:{REMOTE_DIR}/"]
    try:
        r = subprocess.run(scp, timeout=120)
    except subprocess.TimeoutExpired:
        fail("the copy took over two minutes")
    if r.returncode != 0:
        fail(f"scp ended with {r.returncode}")
    _, out = remote(ip, f"cd {REMOTE_DIR} && md5sum *.bin", 30, capture=True)
    there = {w[1]: w[0] for w in (line.split() for line in out.splitlines()) if len(w) == 2}
    for _, name in IMAGES:
        if there.get(name) != sums[name]:
            fail(f"{name} on the pi is not the one here (md5 {there.get(name)}, here {sums[name]})")
    ok("copied, all four the same as here")

    step("Looking for the master's port and esptool on the pi")
    _, out = remote(ip, "ls /dev/sparkles /dev/ttyACM* 2>/dev/null; true", 30, capture=True)
    ports = out.split()
    note("ports: " + (" ".join(ports) or "none"))
    if not ports:
        fail("no /dev/sparkles and no /dev/ttyACM*: is the master plugged into the pi?")
    port = "/dev/sparkles" if "/dev/sparkles" in ports else ports[0]
    code, _ = remote(ip, f"{PI_PYTHON} {ESPTOOL} version >/dev/null", 30)
    if code != 0:
        fail(f"no esptool on the pi: {PI_PYTHON} {ESPTOOL} (PI_MODEL is {PI_MODEL})")
    ok(f"esptool there, flashing through {port}")

    try:
        flash(ip, port)
    finally:
        # also after a failure or ctrl-c, the pi shouldn't be left without its api
        step("Starting the sparkles service again")
        try:
            code, _ = remote(ip, f"echo {PI_PASS} | sudo -S -p '' systemctl start sparkles && systemctl is-active sparkles", 60)
            if code != 0:
                note(f"{RED}systemctl start ended with {code}: on the pi, sudo systemctl start sparkles{RESET}")
        except Failed as e:
            note(f"{RED}{e}: on the pi, sudo systemctl start sparkles{RESET}")

    wait_for_master(ip)
    print(f"\n{GREEN}{BOLD}Done.{RESET} Next: bash ~/Code/SparklesCurrent/push_to_pi.sh {PI_USER}@{ip}", flush=True)


if __name__ == "__main__":
    try:
        main()
    except Failed as e:
        print(f"\n{RED}{BOLD}FAILED:{RESET} {e}", flush=True)
        sys.exit(1)
    except KeyboardInterrupt:
        print(f"\n{YELLOW}stopped{RESET}", flush=True)
        sys.exit(130)
