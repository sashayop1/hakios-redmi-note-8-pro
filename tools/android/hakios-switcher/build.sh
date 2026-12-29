#!/bin/bash
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(cd "$HERE/../../.." && pwd)"
SDK="$ROOT/build/android-sdk"
BT="$SDK/android-11"
JAR="$SDK/android-11/android.jar"
OUT="$ROOT/build/hakios-switcher"

if [ -d "$ROOT/build/jdk11/Contents/Home/bin" ]; then
  export JAVA_HOME="$ROOT/build/jdk11/Contents/Home"
  export PATH="$JAVA_HOME/bin:$PATH"
fi

[ -d "$BT" ] || { echo "No build-tools at $BT"; exit 1; }
[ -f "$JAR" ] || { echo "No android.jar at $JAR"; exit 1; }

rm -rf "$OUT"
mkdir -p "$OUT/classes" "$OUT/apk"

javac -source 1.8 -target 1.8 -bootclasspath "$JAR" -d "$OUT/classes" \
  "$HERE/src/com/hakios/switcher/MainActivity.java"

"$BT/dx" --dex --output="$OUT/apk/classes.dex" "$OUT/classes"

"$BT/aapt" package -f -M "$HERE/AndroidManifest.xml" -I "$JAR" -F "$OUT/unsigned.apk" "$OUT/apk"

KEYSTORE="$OUT/debug.keystore"
if [ ! -f "$KEYSTORE" ]; then
  keytool -genkey -v -keystore "$KEYSTORE" -storepass android -alias hakios -keypass android \
    -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=HakiOS,O=HakiOS,C=US" >/dev/null 2>&1
fi

"$BT/zipalign" -f 4 "$OUT/unsigned.apk" "$OUT/aligned.apk"
"$BT/apksigner" sign --ks "$KEYSTORE" --ks-pass pass:android --key-pass pass:android \
  --out "$ROOT/build/HakiOS-Switcher.apk" "$OUT/aligned.apk"

echo "Built: $ROOT/build/HakiOS-Switcher.apk"
