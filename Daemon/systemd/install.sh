#!/bin/sh
# Installs the Magpie daemon system-wide. Run as root from a directory that
# holds this script, magpied.service and the magpied binary for this machine:
#
#   sudo sh install.sh
#
# Remove it again: sudo sh install.sh remove
set -eu
cd "$(dirname "$0")"

if [ "$(id -u)" != 0 ]; then
    echo "run this with sudo" >&2
    exit 1
fi

if [ "${1:-}" = remove ]; then
    systemctl disable --now magpied 2>/dev/null || true
    rm -f /etc/systemd/system/magpied.service /usr/local/bin/magpied
    systemctl daemon-reload
    echo "magpied removed"
    exit 0
fi

install -m 755 magpied /usr/local/bin/magpied
install -m 644 magpied.service /etc/systemd/system/magpied.service
systemctl daemon-reload
systemctl enable magpied
systemctl restart magpied
sleep 2
systemctl --no-pager --lines=5 status magpied
