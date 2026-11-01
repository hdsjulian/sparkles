#!/bin/bash
# A headless Zero 2 W: memory back from the graphics, swap for the rest, and a
# system log that survives a power cut.
set -e

echo "=== Headless Zero 2 W ==="

# 512 MB is little for the API, pitch detection, keyboard and headband together,
# and pip needs more than that for a moment during setup. Raspberry Pi OS sets
# swap up itself on newer images (rpi-swap); an older one has dphys-swapfile.
if [ -f /etc/dphys-swapfile ]; then
    sed -i 's/^#\?CONF_SWAPSIZE=.*/CONF_SWAPSIZE=1024/' /etc/dphys-swapfile
    systemctl restart dphys-swapfile
fi
echo ">> Swap:"
swapon --show || true

# No screen: the graphics get the least memory the firmware allows, and the
# KMS driver, which reserves its own, is left out.
CONFIG=/boot/firmware/config.txt
[ -f "$CONFIG" ] || CONFIG=/boot/config.txt
if [ ! -f "$CONFIG.sparkles-orig" ]; then
    cp "$CONFIG" "$CONFIG.sparkles-orig"
fi
sed -i 's/^dtoverlay=vc4-kms-v3d/#dtoverlay=vc4-kms-v3d/' "$CONFIG"
if ! grep -q "^gpu_mem=" "$CONFIG"; then
    printf '\n[all]\n# headless: least memory to the graphics\ngpu_mem=16\n' >> "$CONFIG"
fi
echo ">> $CONFIG: KMS off, gpu_mem=16 (takes effect at the next boot)"

# The Pi 5 kept its log in memory only, and a power cut took the reason it
# would not boot with it. Kept on disk now, capped.
mkdir -p /var/log/journal /etc/systemd/journald.conf.d
cat > /etc/systemd/journald.conf.d/sparkles.conf << 'EOF'
[Journal]
Storage=persistent
SystemMaxUse=64M
EOF
systemctl restart systemd-journald
echo ">> System log kept on disk, at most 64 MB"

# the headband's Bluetooth dongle once came up soft-blocked
rfkill unblock bluetooth 2>/dev/null || true

echo "=== Headless setup done ==="
