#!/bin/bash
# Either Pi: a system log that survives a power cut, and Bluetooth for the headband.
set -e

echo "=== System Log and Bluetooth ==="

# The Pi 5 kept its log in memory only, and a power cut took the reason it
# would not boot with it. Kept on disk now, capped.
mkdir -p /var/log/journal /etc/systemd/journald.conf.d
cat > /etc/systemd/journald.conf.d/sparkles.conf << 'CONF'
[Journal]
Storage=persistent
SystemMaxUse=64M
CONF
systemctl restart systemd-journald
echo ">> System log kept on disk, at most 64 MB"

# the headband's Bluetooth dongle once came up soft-blocked
rfkill unblock bluetooth 2>/dev/null || true

echo "=== System log and Bluetooth done ==="
