#!/bin/bash
# Install system-level dependencies
# Whatever apt has prebuilt comes from apt: compiling on a Zero takes ages and
# 512 MB. python-rtmidi has no pip wheel for the Pi's Python 3.13, so apt's
# satisfies the requirement in the venv.
# A Zero 2 W is headless, no Chromium, X or Node: the web ui is built on the mac
# and shipped by push_to_pi.sh. A Pi 5 runs the kiosk and builds its own.
set -e
. "$(dirname "$0")/pi_model.sh"

echo "=== [1/6] System Dependencies ==="

KIOSK=()
if [ "$PI_MODEL" = pi5 ]; then
    KIOSK=(chromium openbox xorg xinit unclutter-xfixes xprintidle i2c-tools gnupg)
fi

sudo apt update
sudo apt install -y \
    python3-pip \
    python3-venv \
    python3-dev \
    python3-aubio \
    python3-numpy \
    python3-pyaudio \
    python3-rtmidi \
    python3-yaml \
    portaudio19-dev \
    libasound2-dev \
    librtmidi-dev \
    nginx \
    git \
    curl \
    ca-certificates \
    avahi-daemon \
    avahi-utils \
    "${KIOSK[@]}"

# Node.js 20 via NodeSource, for the Pi 5's own web ui builds
if [ "$PI_MODEL" = pi5 ]; then
    if ! command -v node &>/dev/null || [ "$(node -e 'process.stdout.write(process.version.slice(1).split(".")[0])')" -lt 20 ]; then
        echo ">> Installing Node.js 20"
        curl -fsSL https://deb.nodesource.com/setup_20.x | sudo -E bash -
        sudo apt install -y nodejs
    else
        echo ">> Node.js $(node --version) already installed"
    fi
fi

# Fix locale — use system default if en_US not available
if locale -a 2>/dev/null | grep -q "en_US.utf8"; then
    update-locale LC_ALL=en_US.UTF-8 LANG=en_US.UTF-8
else
    SYSTEM_LOCALE=$(locale -a 2>/dev/null | grep -i "utf8" | head -1 | sed 's/utf8/UTF-8/')
    update-locale LC_ALL="$SYSTEM_LOCALE" LANG="$SYSTEM_LOCALE"
fi

echo "=== System dependencies installed ==="
