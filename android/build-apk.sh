#!/usr/bin/env bash
set -euo pipefail
# Run relative to android/ so the source and build output paths are stable.
cd "$(dirname "$0")"

# Support both common Android SDK environment variable names.
ANDROID_SDK=${ANDROID_SDK_ROOT:-${ANDROID_HOME:-}}
: "${ANDROID_SDK:?Set ANDROID_HOME to your Android SDK}"
BUILD_TOOLS="${ANDROID_SDK}/build-tools/${BUILD_TOOLS_VERSION:-35.0.1}"
ANDROID_JAR="${ANDROID_SDK}/platforms/android-35/android.jar"
APK="${1:-build/Pip.apk}"

# Recreate compiled Java and DEX output while keeping the signing key.
rm -rf build/classes build/dex
mkdir -p build/classes build/dex "$(dirname "$APK")"
# Compile app sources, convert them to DEX, then package Android resources.
mapfile -t sources < <(find src -name '*.java' -print)
javac -source 11 -target 11 -classpath "$ANDROID_JAR" -d build/classes "${sources[@]}"
jar -cf build/classes.jar -C build/classes .
"$BUILD_TOOLS/d8" --min-api 31 --lib "$ANDROID_JAR" --output build/dex build/classes.jar
"$BUILD_TOOLS/aapt2" link --manifest AndroidManifest.xml -I "$ANDROID_JAR" \
    --min-sdk-version 31 --target-sdk-version 35 --version-code 1 --version-name 1.0 \
    --debug-mode -o build/resources.apk
(cd build/dex && zip -q ../resources.apk classes.dex)
"$BUILD_TOOLS/zipalign" -f 4 build/resources.apk build/aligned.apk
# Keep this key to sign later local builds as updates to the same app.
if [[ ! -f build/debug.keystore ]]; then
    keytool -genkeypair -keystore build/debug.keystore -storepass android -keypass android \
        -alias robotclock -keyalg RSA -keysize 2048 -validity 10000 \
        -dname "CN=Pip Desktop Buddy Development"
fi
# Align, sign, and verify the APK that users install.
"$BUILD_TOOLS/apksigner" sign --v4-signing-enabled false --ks build/debug.keystore --ks-pass pass:android \
    --key-pass pass:android --out "$APK" build/aligned.apk
"$BUILD_TOOLS/apksigner" verify "$APK"
