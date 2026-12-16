# GBA Crossplay

Cross-platform Game Boy Advance emulator with **Wi-Fi multiplayer (link cable emulation)** support for Linux, iOS, and Android.

## Features

- **Multiplayer Link Cable Emulation** - Play 2P/4P games over Wi-Fi (My Boy! style)
- **Pokémon Quetzal 2P Support** - Fixed instant disconnect issue with extended SIO handshake timeout
- **Fast Forward** - Smooth, consistent speed control (2x, 4x, 8x, 16x, MAX/unbounded)
- **Rewind** - Configurable rewind buffer (single player)
- **Save States** - 9 slots + dedicated multiplayer slots (host-only, auto-synced)
- **Gamepad Support** - Bluetooth controllers on all platforms
- **Cross-platform** - Linux (SDL2), iOS (Swift/Metal), Android (Kotlin/JNI)

## Building

### Linux (Desktop)
```bash
# Install dependencies (Arch/Manjaro)
sudo pacman -S sdl2 libpng zlib mgba

# Or Ubuntu/Debian
sudo apt install libsdl2-dev libpng-dev zlib1g-dev libmgba-dev

# Build
make
./linux/gba-crossplay /path/to/game.gba
```

### iOS (iPad/iPhone)
**Requirements:** Mac with Xcode 15+, Apple Developer account (free tier works for 7-day signing)

```bash
# On Mac, run the build script
./build-ios-local.sh
```

This will:
1. Build the app for your connected iPad
2. Create `GBACrossplay-Debug.ipa` in project root
3. Install directly on connected device via USB

**Alternative:** Push to GitHub → GitHub Actions builds IPA automatically (see below).

### Android
```bash
# Open android/ in Android Studio, or:
cd android
./gradlew assembleDebug
# APK at android/app/build/outputs/apk/debug/app-debug.apk
```

## GitHub Actions CI/CD

The repo includes workflows for automatic builds:

1. **Create the repo on GitHub** (if not exists):
   ```bash
   gh repo create AbduBariThayyil/gba-crossplay --public --source=. --push
   ```

2. **Add secrets** in GitHub repo settings:
   - `APPLE_TEAM_ID` - Your Apple Developer Team ID (10 chars)
   - `APPLE_ID` - Your Apple ID email
   - `APP_PASSWORD` - App-specific password from appleid.apple.com

3. **Trigger build** - Push to master or create a tag `v1.0.0`:
   ```bash
   git tag v1.0.0 && git push origin v1.0.0
   ```

4. **Download IPA** - From Actions artifacts (30-day retention) or Releases page

## Multiplayer Usage

### Host (Player 1)
1. Load ROM → Menu → Link Remote → "Host Link Server"
2. Wait for peer or share your IP

### Guest (Player 2)
1. Load **same ROM** (must match CRC32)
2. Menu → Link Remote → Select host from "Nearby Hosts" or "Manual Connect"

### In-Game (Pokémon Quetzal/Gen 3)
1. Both players: Go to Pokémon Center → Cable Club
2. Select **2P/Coop** mode
3. Connection establishes automatically
4. **Multiplayer Save/Load** (Host only):
   - Linux: `Ctrl+1..9` = MP Save, `Ctrl+F1..F9` = MP Load
   - iOS: Menu → "MP Save slot 1 (Synced)" / "MP Load slot 1 (Synced)"
   - Uses dedicated slots 10-18, separate from single-player saves
   - Both players load/save simultaneously

## Fast Forward Controls
- **Linux:** `Page Up` / `Page Down` (or menu)
- **iOS:** Menu → Speed → 2x/4x/8x/MAX
- **Android:** On-screen turbo button

## Architecture

```
core/                 # Shared C libraries
├── link_protocol.h/.c    # Network protocol (TCP, packets)
└── turbo_sync.h/.c       # Frame pacing & turbo coordination

linux/                # Linux SDL2 client
├── src/main.c            # Main loop, input, rendering
├── src/emulator.c        # mGBA integration, SIO driver
└── include/              # Public headers

ios/GBACrossplay/     # iOS Swift app
├── Bridge/EmulatorBridge.m/.h  # C/Obj-C bridge to mGBA
└── Views/                # SwiftUI views

android/              # Android Kotlin + JNI
└── app/src/main/cpp/jni_bridge.c  # Shared C core
```

## Key Fixes in This Version

1. **Pokémon Quetzal 2P Fix** - Extended SIO handshake timeout from 40ms → 120ms for Gen 3 multiplayer
2. **iOS Fast-Forward Stabilization** - Corrected frame pacing to actual GBA timing (16742μs/frame)
3. **Host-Only MP Save/Load** - Dedicated slot namespace (10-18), auto-sync to guest
4. **Cross-platform Turbo Sync** - Host controls speed, clients follow automatically

## License

MIT - See individual mGBA/SDL2 licenses for bundled components.