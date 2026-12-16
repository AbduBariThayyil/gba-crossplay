#!/bin/bash
# Local iOS Build Script
# Run this on a Mac with Xcode installed to build and install on connected iPad

set -e

echo "=== GBA Crossplay iOS Local Build ==="

# Check for Xcode
if ! command -v xcodebuild &> /dev/null; then
    echo "ERROR: xcodebuild not found. Install Xcode from Mac App Store."
    exit 1
fi

# Check for connected iOS device
DEVICE_UDID=$(xcrun devicectl list devices 2>/dev/null | grep -i "ios\|ipad\|iphone" | head -1 | sed -E 's/.*([A-F0-9]{40}).*/\1/')
if [ -z "$DEVICE_UDID" ]; then
    echo "Checking with idevice_id..."
    DEVICE_UDID=$(idevice_id -l 2>/dev/null | head -1)
fi

if [ -z "$DEVICE_UDID" ]; then
    echo "WARNING: No iOS device detected. Will build IPA only."
    BUILD_ONLY=1
else
    echo "Found iOS device: $DEVICE_UDID"
fi

# Get Apple Team ID from keychain or prompt
TEAM_ID=$(security find-identity -v -p codesigning 2>/dev/null | grep -i "apple development\|iphone developer" | head -1 | sed -E 's/.*\(([A-Z0-9]+)\).*/\1/')
if [ -z "$TEAM_ID" ]; then
    echo "Enter your Apple Developer Team ID (found in Apple Developer portal):"
    read -r TEAM_ID
    if [ -z "$TEAM_ID" ]; then
        echo "No Team ID provided. Building with automatic signing (may fail on device)."
        TEAM_ID=""
    fi
fi

cd "$(dirname "$0")/ios/GBACrossplay"

echo "Building with Team ID: ${TEAM_ID:-Automatic}"

# Build for device
xcodebuild \
    -scheme GBACrossplay \
    -configuration Debug \
    -destination generic/platform=iOS \
    -archivePath GBACrossplay-Debug.xcarchive \
    archive \
    CODE_SIGN_STYLE=Automatic \
    DEVELOPMENT_TEAM="${TEAM_ID}" \
    || {
        echo "Trying manual signing..."
        xcodebuild \
            -scheme GBACrossplay \
            -configuration Debug \
            -destination generic/platform=iOS \
            -archivePath GBACrossplay-Debug.xcarchive \
            archive \
            CODE_SIGN_STYLE=Manual \
            CODE_SIGN_IDENTITY="iPhone Developer" \
            DEVELOPMENT_TEAM="${TEAM_ID}"
    }

# Export IPA
cat > ExportOptions.plist << 'EOF'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>method</key>
    <string>development</string>
    <key>teamID</key>
    <string>${TEAM_ID:-}</string>
    <key>compileBitcode</key>
    <false/>
    <key>stripSwiftSymbols</key>
    <true/>
    <key>thinning</key>
    <string><none/></string>
</dict>
</plist>
EOF

xcodebuild -exportArchive \
    -archivePath GBACrossplay-Debug.xcarchive \
    -exportPath ./export-debug \
    -exportOptionsPlist ExportOptions.plist

IPA_FILE=$(ls export-debug/*.ipa 2>/dev/null | head -1)
if [ -n "$IPA_FILE" ]; then
    echo "IPA created: $IPA_FILE"
    cp "$IPA_FILE" ../../GBACrossplay-Debug.ipa
    echo "Copied to project root as GBACrossplay-Debug.ipa"
else
    echo "ERROR: IPA not found in export-debug/"
    exit 1
fi

# Install on device if connected
if [ -z "$BUILD_ONLY" ] && [ -n "$DEVICE_UDID" ]; then
    echo "Installing on device $DEVICE_UDID..."
    xcrun devicectl device install app --device "$DEVICE_UDID" "$IPA_FILE"
    echo "Installed successfully!"
else
    echo "Skipping device install (no device or BUILD_ONLY=1)"
    echo "To install manually: xcrun devicectl device install app --device <UDID> $IPA_FILE"
    echo "Or use: ideviceinstaller -i $IPA_FILE"
fi

echo "=== Build Complete ==="