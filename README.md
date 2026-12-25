# Steinberg CI2+ Unofficial macOS Driver (Apple Silicon & Intel)

A lightweight, native userspace macOS driver for the legacy **Yamaha Steinberg CI2+** USB audio interface (`VID 0x0499`, `PID 0x1502`) on modern macOS (Apple Silicon `arm64` & Intel `x86_64`, macOS 13+).

**No kernel extensions (`.kext`), no Recovery Mode / Reduced Security, and no third-party virtual audio cables required.**

> **Disclaimer:** This is an independent, unofficial community project and is not affiliated with, endorsed by, or supported by Yamaha Corporation or Steinberg Media Technologies GmbH.

## Why this exists

Yamaha/Steinberg discontinued official driver support for the CI2+ after legacy Intel-only kernel extensions (`v1.9.x`). Because the CI2+ advertises vendor-specific USB class `0xFF` instead of standard USB Audio Class `0x01`, macOS ignores it and leaves the unit unconfigured (with its LEDs off).

Underneath the `0xFF` class tag, however, the CI2+ speaks standard **USB Audio Class 1.0 (24-bit / 48 kHz stereo playback + 24-bit / 48 kHz stereo input)**. This project bridges it directly to macOS CoreAudio using only Apple’s public `CoreAudio`, `CoreFoundation`, and `IOKit` frameworks.

## Features

- **Native macOS CoreAudio device** (`Steinberg CI2+`) in System Settings → Sound, Control Center, and DAWs
- **24-bit / 48 kHz stereo output** (headphones & main monitor outputs)
- **24-bit / 48 kHz stereo input** (Mic/Line/Hi-Z inputs 1 & 2)
- **macOS volume & mute controls** (keyboard volume keys work)
- **Hot-plug & sleep/wake recovery** — automatically lights up and appears when plugged in, disappears when unplugged
- **Persistent across reboots** via a per-user `LaunchAgent`
- **Universal binary** (`arm64` + `x86_64`)

*Not implemented:* Cubase-specific AI Knob / hardware transport integration (Interface 3 MIDI/control surface).

## Requirements

- macOS 13 (Ventura) or newer (tested on Apple Silicon macOS 26 Tahoe)
- Steinberg CI2+ connected via USB
- *(Only if building from source)* Xcode Command Line Tools (`xcode-select --install`)

## Installation

### Option 1: From a GitHub Release (prebuilt Universal binary)

1. Download `steinberg-ci2plus-macos-v*.tar.gz` from the **Releases** page and extract it.
2. Open **Terminal**, `cd` into the extracted folder, and run:
   ```zsh
   xattr -cr .
   ./install.sh
   ```
3. Enter your Mac admin password when prompted (`sudo` is needed to copy the HAL plugin into `/Library/Audio/Plug-Ins/HAL/`, install `/usr/local/bin/ci2plusd`, and restart `coreaudiod`).
4. Select **Steinberg CI2+** in **System Settings → Sound**.

### Option 2: Build and install from source

```zsh
git clone https://github.com/laetuz/steinberg-ci2plus-macos.git
cd steinberg-ci2plus-macos
./build-and-install.sh
```

## Uninstall

```zsh
./uninstall.sh
```

## Troubleshooting

- **Lights turn on, device shows up, but no sound from headphones/speakers:** Check the front-panel **MIX** knob on your CI2+ (turn it toward **DAW**) and turn up **PHONES** / **MASTER**.
- **Check daemon status / logs:**
  ```zsh
  cat /tmp/ci2plusd.log
  ```
- **Re-check USB detection:**
  ```zsh
  ioreg -p IOUSB -l | grep -i "Steinberg"
  ```
- **Debug tools (optional):** Run `make tools` to build `build/probe_ci2` (dumps USB descriptors and wakes the unit) and `build/test_tone` (streams a direct 2.5s 440 Hz test tone to the CI2+).

## Architecture

1. **`ci2plusd`** (`/usr/local/bin/ci2plusd`, managed by `~/Library/LaunchAgents/com.local.ci2plusd.plist`):
   - Watches for USB `0499:1502`, sends `SetConfiguration(1)`, opens Audio OUT (`EP 0x01`) and Audio IN (`EP 0x82`) at 24-bit / 48 kHz, and streams isochronous audio to/from POSIX shared memory (`/ci2plus_audio_v1`) with gentle clock-drift tracking and a 500 ms watchdog for hot-plug / sleep recovery.
2. **`SteinbergCI2Plus.driver`** (`/Library/Audio/Plug-Ins/HAL/SteinbergCI2Plus.driver`):
   - A native CoreAudio `AudioServerPlugIn` that reads/writes the lock-free shared memory ring buffers and exposes `Steinberg CI2+` to macOS.

## License

MIT — see [LICENSE](LICENSE).
