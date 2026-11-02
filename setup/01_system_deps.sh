#!/bin/bash
# Install system-level dependencies
# Pi Zero 2 W: headless, so no Chromium, X or Node. The web ui is built on the
# mac and shipped by push_to_pi.sh. Whatever apt has prebuilt comes from apt:
# compiling on a Zero takes ages and 512 MB. python-rtmidi has no pip wheel for
# the Pi's Python 3.13, so apt's satisfies the requirement in the venv.
set -e

echo "=== [1/6] System Dependencies ==="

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
    avahi-utils

# Fix locale — use system default if en_US not available
if locale -a 2>/dev/null | grep -q "en_US.utf8"; then
    update-locale LC_ALL=en_US.UTF-8 LANG=en_US.UTF-8
else
    SYSTEM_LOCALE=$(locale -a 2>/dev/null | grep -i "utf8" | head -1 | sed 's/utf8/UTF-8/')
    update-locale LC_ALL="$SYSTEM_LOCALE" LANG="$SYSTEM_LOCALE"
fi

echo "=== System dependencies installed ==="
