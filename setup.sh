#!/bin/bash
# Sparkles — full setup script, for a Pi Zero 2 W or a Pi 5
# Run once on a fresh Raspberry Pi OS (64-bit, Lite on the Zero), with internet
# for apt and pip. push_to_pi.sh --setup does it from the mac: clone, website,
# this script, with its PI_MODEL setting. Run by hand the board says which it is.
# Usage: sudo bash setup.sh   (or sudo PI_MODEL=pi5 bash setup.sh)
#
# zero2w: headless, no kiosk and no display. The web ui is built on the mac and
# shipped by every push_to_pi.sh, so the Zero needs no Node either.
# pi5: the Chromium kiosk on the 7-inch display, and builds its own web ui.
set -e

REPO=/home/julian/sparkles
SETUP_DIR="$REPO/setup"

if [ "$EUID" -ne 0 ]; then
    echo "Please run as root: sudo bash setup.sh"
    exit 1
fi

. "$SETUP_DIR/pi_model.sh"
[ "$PI_MODEL" = pi5 ] && NAME="Pi 5" || NAME="Pi Zero 2 W"

echo "========================================"
echo "  Sparkles $NAME Setup"
echo "========================================"
echo ""

bash "$SETUP_DIR/01_system_deps.sh"
echo ""
if [ "$PI_MODEL" = zero2w ]; then
    bash "$SETUP_DIR/05_headless.sh"     # swap first: pip needs it on 512 MB
    echo ""
fi
bash "$SETUP_DIR/02_python_deps.sh"
echo ""
bash "$SETUP_DIR/03_folders.sh"
echo ""
bash "$SETUP_DIR/04_services.sh"
echo ""
if [ "$PI_MODEL" = pi5 ]; then
    bash "$SETUP_DIR/05_kiosk.sh"
    echo ""
fi
bash "$SETUP_DIR/06_wifi.sh"
echo ""
if [ "$PI_MODEL" = pi5 ]; then
    bash "$SETUP_DIR/07_display.sh"
    echo ""
fi
bash "$SETUP_DIR/08_system.sh"
echo ""

echo "========================================"
echo "  Setup complete!"
echo ""
echo "  Next steps:"
echo "  - Add MIDI songs to /home/julian/sparkles/songs/"
if [ "$PI_MODEL" = pi5 ]; then
    echo "  - Reboot to start the kiosk: sudo reboot"
    echo "    The display and the wifi fallback take effect then: without"
    echo "    WLIAN in range the Pi opens the Sparkles network (10.42.0.1)."
else
    echo "  - Reboot when ready: sudo reboot"
    echo "    Graphics memory and the wifi fallback take effect then: without"
    echo "    WLIAN in range the Zero opens the Sparkles network (10.42.0.1)."
fi
echo "========================================"
