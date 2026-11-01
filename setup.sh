#!/bin/bash
# Sparkles Pi Zero 2 W — full setup script
# Run once on a fresh Raspberry Pi OS Lite (64-bit), with internet for apt and
# pip. push_to_pi.sh --setup does it from the mac: clone, website, this script.
# Usage: sudo bash setup.sh
#
# Headless: no kiosk and no display. The web ui is built on the mac and shipped
# by every push_to_pi.sh, so the Zero needs no Node either.
set -e

REPO=/home/julian/sparkles
SETUP_DIR="$REPO/setup"

echo "========================================"
echo "  Sparkles Pi Zero 2 W Setup"
echo "========================================"
echo ""

if [ "$EUID" -ne 0 ]; then
    echo "Please run as root: sudo bash setup.sh"
    exit 1
fi

bash "$SETUP_DIR/01_system_deps.sh"
echo ""
bash "$SETUP_DIR/05_headless.sh"     # swap first: pip needs it on 512 MB
echo ""
bash "$SETUP_DIR/02_python_deps.sh"
echo ""
bash "$SETUP_DIR/03_folders.sh"
echo ""
bash "$SETUP_DIR/04_services.sh"
echo ""
bash "$SETUP_DIR/06_wifi.sh"
echo ""

echo "========================================"
echo "  Setup complete!"
echo ""
echo "  Next steps:"
echo "  - Add MIDI songs to /home/julian/sparkles/songs/"
echo "  - Reboot when ready: sudo reboot"
echo "    Graphics memory and the wifi fallback take effect then: without"
echo "    WLIAN in range the Zero opens the Sparkles network (10.42.0.1)."
echo "========================================"
