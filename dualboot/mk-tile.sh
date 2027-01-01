#!/usr/bin/env bash
# Builds out/yupei-linux-tile.apk: the HyperOS quick settings tile "Arch Linux"
# (dualboot/android-tile). Host tools: Android SDK build-tools + platform 35,
# a JDK 17. Signed with a local key (out/yupei-tile.keystore, made once).
set -euo pipefail
cd "$(dirname "$0")/.."
. ./config.sh
SDK=${ANDROID_HOME:-$HOME/Library/Android/sdk}
BT=$(ls -d "$SDK"/build-tools/* | sort -V | tail -1)
JAR=$SDK/platforms/android-35/android.jar
JAVA_HOME=${JAVA_HOME:-$( [ -d /opt/homebrew/opt/openjdk@17 ] && echo /opt/homebrew/opt/openjdk@17 )}
export PATH=$JAVA_HOME/bin:$PATH
S=dualboot/android-tile
T=$(mktemp -d)
"$BT/aapt2" compile --dir "$S/res" -o "$T/res.zip"
"$BT/aapt2" link -I "$JAR" --manifest "$S/AndroidManifest.xml" -o "$T/base.apk" "$T/res.zip" --java "$T/gen"
mkdir -p "$T/classes"
javac --release 17 -nowarn -classpath "$JAR" -d "$T/classes" \
    $(find "$S/src" "$T/gen" -name '*.java')
"$BT/d8" --min-api 33 --lib "$JAR" --output "$T" $(find "$T/classes" -name '*.class')
(cd "$T" && zip -q base.apk classes.dex)
"$BT/zipalign" -f 4 "$T/base.apk" "$T/aligned.apk"
KS=$OUT/yupei-tile.keystore
[ -f "$KS" ] || keytool -genkeypair -keystore "$KS" -storepass yupeitile -keypass yupeitile -alias tile \
    -keyalg RSA -keysize 2048 -validity 10000 -dname "CN=yupei dual boot" >/dev/null 2>&1
"$BT/apksigner" sign --ks "$KS" --ks-pass pass:yupeitile --key-pass pass:yupeitile --out "$OUT/yupei-linux-tile.apk" "$T/aligned.apk"
rm -rf "$T"
echo "tile app: $OUT/yupei-linux-tile.apk"
