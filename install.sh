#!/bin/bash
# Installs and starts the airplane light service. Run with sudo.
set -euo pipefail
[ "$EUID" -eq 0 ] || { echo "Run with sudo."; exit 1; }
if [ -e /usr/lib/systemd/system/airplane-led.service ]; then
  echo "Already installed as a package; remove that first."; exit 1
fi
cd "$(dirname "$(readlink -f "$0")")"
install -Dm755 airplane-led.py /usr/local/lib/airplane-led/airplane-led.py
install -Dm644 airplane-led.service /etc/systemd/system/airplane-led.service
[ -e /etc/airplane-led.conf ] || install -Dm644 airplane-led.conf /etc/airplane-led.conf
systemctl daemon-reload
systemctl enable airplane-led.service
systemctl restart airplane-led.service
sleep 2
systemctl --no-pager --lines=5 status airplane-led.service
