#!/bin/bash
# Stops and removes the airplane light service. Run with sudo.
set -euo pipefail
[ "$EUID" -eq 0 ] || { echo "Run with sudo."; exit 1; }
systemctl disable --now airplane-led.service || true
rm -f /etc/systemd/system/airplane-led.service /usr/local/lib/airplane-led/airplane-led.py
rmdir /usr/local/lib/airplane-led 2>/dev/null || true
systemctl daemon-reload
echo "Removed. Your settings are still in /etc/airplane-led.conf."
