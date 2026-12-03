#!/bin/bash
# Create virtualenv and install Python dependencies
set -e
. "$(dirname "$0")/pi_model.sh"

echo "=== [2/6] Python Dependencies ==="

VENV=/home/julian/myenv
REPO=/home/julian/sparkles
PIP="$VENV/bin/pip"

# Create venv if it doesn't exist
if [ ! -d "$VENV" ]; then
    python3 -m venv "$VENV" --system-site-packages
    echo "Created virtualenv at $VENV"
fi

"$PIP" install --no-user --upgrade pip

# Both requirement files. A Zero leaves out what it has no use for: meshtastic is
# only called as a command when a mesh radio is plugged in, and the pitch
# detector never used music21, which costs 100 MB and half a minute to import.
REQS=$(mktemp)
cat "$REPO/sparkles-api/requirements.txt" "$REPO/pitchdetector/requirements.txt" > "$REQS"
if [ "$PI_MODEL" = zero2w ]; then
    sed -i -E '/^(meshtastic|music21)/Id' "$REQS"
fi
"$PIP" install --no-user -r "$REQS"
rm -f "$REQS"

if [ "$PI_MODEL" = pi5 ]; then
    # PlatformIO, for building and flashing firmware here. The platform goes into
    # julian's ~/.platformio, where push_to_pi.sh --firmware finds its esptool.
    if ! "$VENV/bin/pio" --version &>/dev/null; then
        echo ">> Installing PlatformIO"
        "$PIP" install --no-user platformio
        sudo -u julian "$VENV/bin/pio" platform install espressif32
    else
        echo ">> PlatformIO already installed"
    fi
else
    # esptool for flashing the master from here (push_to_pi.sh --firmware). Building
    # firmware needs PlatformIO and its toolchain, too much for a Zero: the mac
    # builds, the Zero only flashes. 4.x for the write_flash spelling used there.
    "$PIP" install --no-user "esptool>=4.7,<5"
fi

# setup.sh runs as root; the services and update.sh run as julian
chown -R julian:julian "$VENV"

echo "=== Python dependencies installed ==="
