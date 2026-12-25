#!/bin/zsh
set -euo pipefail

PLIST_DEST="$HOME/Library/LaunchAgents/com.local.ci2plusd.plist"
launchctl bootout "gui/$(id -u)" "$PLIST_DEST" 2>/dev/null || true
rm -f "$PLIST_DEST"
sudo rm -rf /Library/Audio/Plug-Ins/HAL/SteinbergCI2Plus.driver
sudo rm -f /usr/local/bin/ci2plusd
sudo killall coreaudiod || true
echo "Uninstalled Steinberg CI2+ driver and daemon."
