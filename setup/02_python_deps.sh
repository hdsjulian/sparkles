#!/bin/bash
# Create virtualenv and install Python dependencies
set -e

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

# Both requirement files, less what a Zero 2 W has no use for: meshtastic is
# only called as a command when a mesh radio is plugged in, and the pitch
# detector never used music21, which costs 100 MB and half a minute to import.
REQS=$(mktemp)
cat "$REPO/sparkles-api/requirements.txt" "$REPO/pitchdetector/requirements.txt" \
    | grep -v -i -e '^meshtastic' -e '^music21' > "$REQS"
"$PIP" install --no-user -r "$REQS"
rm -f "$REQS"

# esptool for flashing the master from here (push_to_pi.sh --firmware). Building
# firmware needs PlatformIO and its toolchain, too much for a Zero: the mac
# builds, the Zero only flashes. 4.x for the write_flash spelling used there.
"$PIP" install --no-user "esptool>=4.7,<5"

# setup.sh runs as root; the services and update.sh run as julian
chown -R julian:julian "$VENV"

echo "=== Python dependencies installed ==="
