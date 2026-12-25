#!/bin/zsh
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
LAUNCH_AGENTS="$HOME/Library/LaunchAgents"
PLIST_DEST="$LAUNCH_AGENTS/com.local.ci2plusd.plist"

if [[ ! -x "$SCRIPT_DIR/build/ci2plusd" || ! -d "$SCRIPT_DIR/build/SteinbergCI2Plus.driver" ]]; then
  echo "Prebuilt binaries not found — building locally..."
  (cd "$SCRIPT_DIR" && make)
fi

echo "1) Stopping any existing ci2plusd and installing files (requires admin password)..."
launchctl bootout "gui/$(id -u)" "$PLIST_DEST" 2>/dev/null || true
sudo mkdir -p /usr/local/bin
sudo rm -f /usr/local/bin/ci2plusd
sudo cp "$SCRIPT_DIR/build/ci2plusd" /usr/local/bin/ci2plusd
sudo chmod 755 /usr/local/bin/ci2plusd

sudo rm -rf /Library/Audio/Plug-Ins/HAL/SteinbergCI2Plus.driver
sudo cp -R "$SCRIPT_DIR/build/SteinbergCI2Plus.driver" /Library/Audio/Plug-Ins/HAL/SteinbergCI2Plus.driver
sudo chown -R root:wheel /Library/Audio/Plug-Ins/HAL/SteinbergCI2Plus.driver
sudo xattr -cr /Library/Audio/Plug-Ins/HAL/SteinbergCI2Plus.driver /usr/local/bin/ci2plusd
sudo codesign --force --deep --sign - /Library/Audio/Plug-Ins/HAL/SteinbergCI2Plus.driver
sudo codesign --force --sign - /usr/local/bin/ci2plusd

if [[ "$(uname -m)" == "arm64" && -d /Library/Extensions/YamahaSteinbergUSBAudio.kext ]]; then
  if file /Library/Extensions/YamahaSteinbergUSBAudio.kext/Contents/MacOS/* 2>/dev/null | grep -q "x86_64" && ! file /Library/Extensions/YamahaSteinbergUSBAudio.kext/Contents/MacOS/* 2>/dev/null | grep -q "arm64"; then
    echo ""
    echo "Note: Found an older Intel-only YamahaSteinbergUSBAudio.kext in /Library/Extensions."
    echo "It does not affect this driver, but if you do not need it you can remove it manually."
    echo ""
  fi
fi

echo "2) Starting ci2plusd background daemon (LaunchAgent)..."
mkdir -p "$LAUNCH_AGENTS"
cp "$SCRIPT_DIR/com.local.ci2plusd.plist" "$PLIST_DEST"
launchctl bootout "gui/$(id -u)" "$PLIST_DEST" 2>/dev/null || true
launchctl bootstrap "gui/$(id -u)" "$PLIST_DEST"

sleep 2

echo "3) Restarting macOS CoreAudio daemon..."
sudo killall coreaudiod

sleep 3

echo "4) Verifying..."
echo "--- ci2plusd log ---"
tail -n 10 /tmp/ci2plusd.log 2>/dev/null || true
echo "--- Audio devices ---"
system_profiler SPAudioDataType | grep -A 8 -i "Steinberg" || true
echo ""
echo "Done! Select 'Steinberg CI2+' in System Settings > Sound."
