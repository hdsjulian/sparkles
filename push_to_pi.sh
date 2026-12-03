#!/bin/bash
# Run ON THE MAC. Bundles the current branch, copies it to the Pi over the local
# link (no internet needed either side), then runs update.sh on the Pi — which
# detects there's no internet and pulls from the bundle instead of GitHub.
#
# --firmware also builds the client and master here, flashes the master on the
# Pi from that build, and then has the Pi update every board over its own wifi,
# one by one and never more than five away at once. Ctrl-C during that stops
# the asking; boards already away finish on their own.
#
# PI_MODEL says which Pi this goes to, zero2w (the default) or pi5. A Zero 2 W
# gets the web ui built here and shipped along, it has neither the memory nor a
# Node for it. A Pi 5 builds its own and shows it in the kiosk. The Pi is asked
# what it is before anything is copied, and a setting that does not match stops
# here: set up headless, a Pi 5 would lose its screen.
#
# --setup installs a fresh Raspberry Pi OS Lite from scratch: clones the code
# from the bundle and runs setup.sh, which needs internet on the Pi for apt and
# pip (a phone hotspot will do). --restore DIR brings back settings saved from
# an old Pi, as in ~/pi-rescue: brain, MIDI, colours, schedule, speaker, air,
# the login key and the guided test recordings.
#
# usage: [PI_MODEL=pi5] bash push_to_pi.sh [--setup] [--restore DIR] [--firmware] [pi-host]
#   pi-host defaults to julian@sparkles.local (or $PI_HOST); on the Sparkles
#   hotspot use julian@10.42.0.1

set -e

FIRMWARE=0
SETUP=0
RESTORE=""
while [ $# -gt 0 ]; do
    case "$1" in
        --firmware) FIRMWARE=1; shift ;;
        --setup)    SETUP=1; shift ;;
        --restore)  RESTORE="${2%/}"; shift 2 ;;
        -*)         echo "unknown option $1"; exit 1 ;;
        *)          break ;;
    esac
done
if [ -n "$RESTORE" ] && [ ! -d "$RESTORE" ]; then
    echo "FAILED: no folder $RESTORE to restore from"
    exit 1
fi

PI_MODEL="${PI_MODEL:-zero2w}"
if [ "$PI_MODEL" != zero2w ] && [ "$PI_MODEL" != pi5 ]; then
    echo "FAILED: PI_MODEL has to be zero2w or pi5, not $PI_MODEL"
    exit 1
fi

PI="${1:-${PI_HOST:-julian@sparkles.local}}"
# sparkles.local needs mDNS to get through; on the Pi's own hotspot it is 10.42.0.1
if [ -z "$1" ] && [ -z "$PI_HOST" ] && ! nc -z -G 5 sparkles.local 22 >/dev/null 2>&1; then
    echo "note: sparkles.local not answering, trying 10.42.0.1"
    PI=julian@10.42.0.1
fi
# Hardcoded on purpose, same as the sudo password in update.sh: local
# installation, and being prompted twice a deploy is the actual cost here.
# Override with PI_PASS. `ssh-copy-id "$PI"` once would retire this entirely.
PI_PASS="${PI_PASS:-raspi}"
# the web ui's admin, which starts the board updates; override with ADMIN_PASS
ADMIN_PASS="${ADMIN_PASS:-admin}"

# a Pi this mac has not seen under that name is taken on first sight: sshpass
# can't answer ssh's question about it and gave up without a word
SSH_OPTS=(-o ConnectTimeout=10 -o StrictHostKeyChecking=accept-new)
if command -v sshpass >/dev/null 2>&1; then
    SSH=(sshpass -p "$PI_PASS" ssh "${SSH_OPTS[@]}")
    SCP=(sshpass -p "$PI_PASS" scp "${SSH_OPTS[@]}")
else
    echo "note: sshpass not installed — you will be prompted for the password"
    echo "      brew install hudochenkov/sshpass/sshpass   (or run ssh-copy-id $PI once)"
    SSH=(ssh "${SSH_OPTS[@]}")
    SCP=(scp "${SSH_OPTS[@]}")
fi

# sshpass prints nothing when it gives up, only its exit code says why
explain() {
    case "$1" in
        5)   echo "FAILED: the Pi turned the password down, set PI_PASS" ;;
        6)   echo "FAILED: ssh wanted the Pi's host key confirmed: run  ssh $PI  once and answer yes" ;;
        255) echo "FAILED: ssh could not get to $PI, see above. On the Sparkles wifi? Or pass julian@10.42.0.1" ;;
        *)   echo "FAILED with exit code $1" ;;
    esac
    exit "$1"
}
REPO="$(cd "$(dirname "$0")" && pwd)"
BRANCH="$(git -C "$REPO" rev-parse --abbrev-ref HEAD)"
BUNDLE=/tmp/sparkles-update.bundle
FW=/tmp/sparkles-firmware
UI_TAR=/tmp/sparkles-ui-build.tgz
RESTORE_TAR=/tmp/sparkles-restore.tgz

echo "=== Asking $PI what it is ==="
BOARD="$("${SSH[@]}" "$PI" "tr -d '\0' < /proc/device-tree/model")" || explain $?
case "$BOARD" in
    *"Zero 2"*) SEEN=zero2w ;;
    *"Pi 5"*)   SEEN=pi5 ;;
    *)          SEEN="" ;;
esac
if [ "$SEEN" != "$PI_MODEL" ]; then
    echo "FAILED: PI_MODEL is $PI_MODEL, but $PI is a ${BOARD:-board that does not say what it is}"
    [ -z "$SEEN" ] || echo "        PI_MODEL=$SEEN bash push_to_pi.sh deploys to it"
    exit 1
fi
echo "$BOARD"

if [ "$FIRMWARE" = "1" ]; then
    if [ -n "$(git -C "$REPO" status --porcelain -- src lib platformio.ini)" ]; then
        echo "note: src/, lib/ or platformio.ini have uncommitted changes. They go into the"
        echo "      firmware, but the Pi's own code only gets what is committed."
    fi
    echo "=== Building client and master firmware ==="
    pio run -d "$REPO" -e Client_Device -e Master_Pi
    rm -rf "$FW"
    mkdir -p "$FW/master"
    cp "$REPO/.pio/build/Client_Device/firmware.bin" "$FW/client.bin"
    cp "$REPO/.pio/build/Master_Pi/"{bootloader,partitions,firmware}.bin "$FW/master/"
    cp ~/.platformio/packages/framework-arduinoespressif32/tools/partitions/boot_app0.bin "$FW/master/"
fi

if [ "$PI_MODEL" = zero2w ]; then
    echo "=== Building the web ui ==="
    UI="$REPO/sparkles-ui"
    # an old node earlier on the PATH (node@14, its icu long gone) hid a working one.
    # The braces keep bash's own "Abort trap" about the crash out of the output.
    if ! { (node -v) >/dev/null 2>&1; } 2>/dev/null; then
        for d in /opt/homebrew/bin /usr/local/bin; do
            if { "$d/node" -v >/dev/null 2>&1; } 2>/dev/null; then PATH="$d:$PATH"; break; fi
        done
    fi
    if ! { (node -v) >/dev/null 2>&1; } 2>/dev/null; then
        echo "FAILED: no working node on this mac, brew install node"
        exit 1
    fi
    if [ -n "$(git -C "$REPO" status --porcelain -- sparkles-ui)" ]; then
        echo "note: sparkles-ui has uncommitted changes. They go into the website, but"
        echo "      the Pi's own code only gets what is committed."
    fi
    if [ ! -d "$UI/node_modules" ] || [ "$UI/package.json" -nt "$UI/node_modules/.package-lock.json" ]; then
        (cd "$UI" && npm install --legacy-peer-deps --silent)
    fi
    if ! (cd "$UI" && npm run build) > /tmp/sparkles-ui-build.log 2>&1; then
        tail -20 /tmp/sparkles-ui-build.log
        echo "FAILED: the web ui did not build"
        exit 1
    fi
    # no mac metadata: the Pi's tar would complain about every file
    COPYFILE_DISABLE=1 tar --no-xattrs -czf "$UI_TAR" -C "$UI" build
fi

if [ -n "$RESTORE" ]; then
    # the logins stay as git has them: the users file was not among what was saved
    KEEP=()
    for f in brain.json midi_params.json colors.json schedule.json speaker.json air.json \
             .secret_key recordings; do
        [ -e "$RESTORE/$f" ] && KEEP+=("$f")
    done
    echo "=== Restoring from $RESTORE: ${KEEP[*]} ==="
    COPYFILE_DISABLE=1 tar --no-xattrs -czf "$RESTORE_TAR" -C "$RESTORE" "${KEEP[@]}"
fi

echo "=== Bundling $BRANCH ==="
git -C "$REPO" bundle create "$BUNDLE" "$BRANCH"

echo "=== Copying to $PI ==="
"${SCP[@]}" "$BUNDLE" "$PI:/tmp/sparkles-update.bundle" || explain $?
if [ "$PI_MODEL" = zero2w ]; then
    "${SCP[@]}" "$UI_TAR" "$PI:$UI_TAR" || explain $?
fi
if [ -n "$RESTORE" ]; then
    "${SCP[@]}" "$RESTORE_TAR" "$PI:$RESTORE_TAR" || explain $?
fi
if [ "$FIRMWARE" = "1" ]; then
    "${SCP[@]}" -r "$FW" "$PI:/tmp/" || explain $?
fi

# setup/04_services.sh gives julian sudo without a password, but a Pi set up
# before it never had it: every deploy stopped at the restart to ask, and the API
# couldn't set the clock. The same file, once, checked by visudo before it is in.
# Should the password above not do for sudo, it asks this one time.
echo "=== Checking passwordless sudo on $PI ==="
"${SSH[@]}" -t "$PI" "sudo -n true 2>/dev/null && echo 'already set up' && exit 0; \
  echo 'julian ALL=(ALL) NOPASSWD: ALL' > /tmp/sparkles-sudoers && \
  { echo '$PI_PASS' | sudo -S -p '' true 2>/dev/null || sudo true; } && \
  sudo visudo -cf /tmp/sparkles-sudoers && \
  sudo install -m 440 -o root -g root /tmp/sparkles-sudoers /etc/sudoers.d/sparkles-flash && \
  rm -f /tmp/sparkles-sudoers && echo 'set up, sudo will not ask again'" || explain $?

FLASH=""
FLASHED=""
if [ "$FIRMWARE" = "1" ]; then
    # The client binary goes where the API serves it from. The bridge holds the
    # master's port, so the service stops for the flash and update.sh starts it
    # again, flashed or not; only then does a failed flash end this script,
    # before any board has been asked. esptool is called directly with what
    # `pio run -v -e Master_Pi -t upload` uses: pio can't flash a binary it did
    # not build, with -t nobuild this platform leaves the offsets out. The Zero has
    # esptool in its venv, the Pi 5 the one PlatformIO brought.
    [ "$PI_MODEL" = pi5 ] && ESPTOOL='~/.platformio/packages/tool-esptoolpy/esptool.py' || ESPTOOL='-m esptool'
    FLASH="cp $FW/client.bin sparkles-api/firmware.bin && \
      echo '$PI_PASS' | sudo -S -p '' systemctl stop sparkles && \
      flashed=0 && \
      if (cd $FW/master && /home/julian/myenv/bin/python3 $ESPTOOL \
            --chip esp32s3 --port /dev/sparkles --baud 921600 --before default_reset --after hard_reset \
            write_flash -z --flash_mode dio --flash_freq 80m --flash_size detect \
            0x0000 bootloader.bin 0x8000 partitions.bin 0xe000 boot_app0.bin 0x10000 firmware.bin) && \
         (cd sparkles-api && /home/julian/myenv/bin/python3 -c 'import compile; compile._dtr_reset()'); \
      then flashed=1; else echo '=== MASTER FLASH FAILED, no board will be touched ==='; fi && "
    FLASHED=' && [ $flashed = 1 ]'
fi

# Pull the bundle into the Pi's repo FIRST, from here — this updates update.sh
# itself to the offline-capable version before we run it (bootstrap: the Pi's
# on-disk update.sh may predate the offline logic). Then run it; its own bundle
# pull is a harmless already-up-to-date no-op. -t streams sudo/npm output back.
# the web ui swapped in whole, so a page is never served half old, half new
UNPACK=""
if [ "$PI_MODEL" = zero2w ]; then
    UNPACK="rm -rf sparkles-ui/build.new && mkdir -p sparkles-ui/build.new && \
      tar -xzf $UI_TAR -C sparkles-ui/build.new --strip-components=1 && \
      rm -rf sparkles-ui/build && mv sparkles-ui/build.new sparkles-ui/build && "
fi
RESTORED=""
if [ -n "$RESTORE" ]; then
    RESTORED="tar -xzf $RESTORE_TAR -C sparkles-api && echo 'settings restored' && "
fi

if [ "$SETUP" = "1" ]; then
    # A fresh Pi has no code yet: cloned from the bundle, with GitHub as origin
    # for later, and no upstream, so update.sh takes the bundle rather than
    # pulling a branch GitHub may not have. setup.sh needs internet on the Pi.
    # Raspberry Pi OS Lite comes without git, and the clone is before setup.sh.
    ORIGIN_URL="$(git -C "$REPO" remote get-url origin 2>/dev/null || true)"
    echo "=== Installing on $PI: clone, setup.sh (apt and pip, a while on a Zero) ==="
    "${SSH[@]}" -t "$PI" "set -e; \
      command -v git >/dev/null || { sudo apt-get update -qq && sudo apt-get install -y -qq git; }; \
      if [ ! -d ~/sparkles/.git ]; then \
        git clone -q -b '$BRANCH' /tmp/sparkles-update.bundle ~/sparkles && \
        { git -C ~/sparkles branch --unset-upstream 2>/dev/null || true; } && \
        { [ -z '$ORIGIN_URL' ] || git -C ~/sparkles remote set-url origin '$ORIGIN_URL'; }; \
      else \
        git -C ~/sparkles pull -q /tmp/sparkles-update.bundle '$BRANCH'; \
      fi && \
      cd ~/sparkles && $UNPACK sudo PI_MODEL=$PI_MODEL bash ~/sparkles/setup.sh && \
      $RESTORED PI_MODEL=$PI_MODEL bash ~/sparkles/update.sh" || explain $?
    if [ "$PI_MODEL" = pi5 ]; then
        echo "=== Done. Reboot the Pi when ready (ssh $PI sudo reboot): the display, the kiosk"
        echo "    and the wifi fallback take effect then. Without WLIAN in range it opens Sparkles (10.42.0.1)"
    else
        echo "=== Done. Reboot the Pi when ready (ssh $PI sudo reboot): graphics memory and the"
        echo "    wifi fallback take effect then. Without WLIAN in range it opens Sparkles (10.42.0.1)"
    fi
    exit 0
fi

echo "=== Pulling bundle + running update.sh on $PI ==="
# auth_config.yaml is rewritten by auth.py at startup, so the pi's copy is always
# dirty and this pull would abort on it. Set it aside first; update.sh (the fresh
# one this pull installs) merges the live users back out of the copy.
"${SSH[@]}" -t "$PI" "set -e; cd ~/sparkles && \
  if [ -f sparkles-api/auth_config.yaml ] && ! git diff --quiet -- sparkles-api/auth_config.yaml; then \
    cp sparkles-api/auth_config.yaml sparkles-api/auth_config.local.yaml && \
    git checkout -- sparkles-api/auth_config.yaml; \
  fi && \
  git pull /tmp/sparkles-update.bundle '$BRANCH' && $UNPACK $RESTORED $FLASH PI_MODEL=$PI_MODEL bash ~/sparkles/update.sh$FLASHED" || explain $?

if [ "$FIRMWARE" != "1" ]; then
    echo "=== Done. Firmware untouched; push_to_pi.sh --firmware flashes the master and updates the boards"
    exit 0
fi

# The API restarted and the master rebooted, so wait for both: logged in, the
# port open and a first frame from the master, which means its loop is running.
# Straight to the Pi over http, the laptop is on its wifi anyway.
HOST="${PI#*@}"
JAR="$(mktemp)"
echo "=== Waiting for the Pi's API and the master ==="
for i in $(seq 60); do
    code="$(curl -s -o /dev/null -w '%{http_code}' -c "$JAR" -H 'Content-Type: application/json' \
        -d "{\"username\":\"admin\",\"password\":\"$ADMIN_PASS\"}" "http://$HOST/api/login" || true)"
    if [ "$code" = "401" ]; then
        echo "The Pi turned down admin's password, set ADMIN_PASS. No board has been touched."
        exit 1
    fi
    if [ "$code" = "200" ]; then
        status="$(curl -s -b "$JAR" "http://$HOST/serial-status" || true)"
        if echo "$status" | grep -Eq '"connected": ?true' && echo "$status" | grep -Eq '"lastFrameAge": ?[0-9]'; then
            break
        fi
    fi
    if [ "$i" = "60" ]; then
        echo "The master did not come back within two minutes. No board has been touched."
        exit 1
    fi
    sleep 2
done

echo "=== Updating the boards ==="
curl -sN -b "$JAR" "http://$HOST/otaRollout" | python3 -u -c '
import json, sys
for line in sys.stdin:
    if line.startswith("data: "):
        print(json.loads(line[6:]).get("msg", line[6:].strip()))
    elif line.strip() and not line.startswith("event: "):
        print(line.strip())   # an error answer instead of the stream
'
rm -f "$JAR"
