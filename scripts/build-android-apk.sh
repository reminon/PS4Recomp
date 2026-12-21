#!/usr/bin/env bash
# Packages the recompiled game (libps4_app.so, from `ps4-recomp -target android-arm64`) into an
# APK: a NativeActivity whose library is the game, plus the dex of the Java dialog layer
# (pkg/runtime/modules/libSceVideoOut/android/ps4recomp/*.java: dialogs, touch controls, settings menu).
#
#   scripts/build-android-apk.sh <out dir> [game title]
#
# <out dir> is the directory the CLI wrote libps4_app.so and guest_image.bin to. The game title
# (default: the name of <out dir>) is the app's name on the device, and the APK file and the
# application id are made from it: "Hotline Miami 2" gives <out dir>/Hotline_Miami_2.apk and
# org.ps4recomp.hotline_miami_2, so each game installs as its own app. The APK is signed with a key kept in ~/.android/ps4recomp.keystore (made on first
# use), so every build of it installs over the one before. The game's own files and guest_image.bin
# go to /sdcard/PS4Recomp/<game>/ on the device (see ps4_android_host.c); they are not in the APK.
#
# Tools: an Android SDK with build-tools and platforms/android-33 (ANDROID_HOME, ANDROID_SDK_ROOT,
# /opt/android-sdk or /usr/lib/android-sdk), a JDK (javac, keytool) and python3.
set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $0 <out dir> [title [game folder]]" >&2
    exit 2
fi
repo="$(cd "$(dirname "$0")/.." && pwd)"
out="$(cd "$1" && pwd)"
label="${2:-$(basename "$out")}"
id_part() { printf '%s' "$1" | tr 'A-Z' 'a-z' | tr -c 'a-z0-9\n' '_' | sed 's/^[0-9_]*//'; }
name_part="$(id_part "$label")"
[ -n "$name_part" ] || name_part="game"
# A third argument names the game folder (/sdcard/PS4Recomp/<folder>) this app shares with the game's
# other executables: the application id becomes org.ps4recomp.<folder>.<title>, which is what
# sceSystemServiceLoadExec looks for ("/app0/Journey/journey.elf" -> <folder>.journey).
folder="${3:-}"
if [ -n "$folder" ]; then
    folder_part="$(id_part "$folder")"
    [ -n "$folder_part" ] || { echo "game folder name has no letters" >&2; exit 2; }
    app_id="org.ps4recomp.$folder_part.$name_part"
else
    app_id="org.ps4recomp.$name_part"
fi
file_name="$(printf '%s' "$label" | tr -c 'A-Za-z0-9\n' '_' | tr -s '_' | sed 's/^_//; s/_$//')"
[ -n "$file_name" ] || file_name="game"
apk="$out/$file_name.apk"
xml_label="$(printf '%s' "$label" | sed 's/&/\&amp;/g; s/</\&lt;/g; s/>/\&gt;/g; s/"/\&quot;/g')"

lib="$out/libps4_app.so"
[ -f "$lib" ] || { echo "$lib not found: build the game first" >&2; exit 1; }

sdk=""
for d in "${ANDROID_HOME:-}" "${ANDROID_SDK_ROOT:-}" /opt/android-sdk /usr/lib/android-sdk; do
    if [ -n "$d" ] && [ -d "$d/build-tools" ]; then sdk="$d"; break; fi
done
[ -n "$sdk" ] || { echo "no Android SDK with build-tools found" >&2; exit 1; }
bt="$sdk/build-tools/$(ls "$sdk/build-tools" | sort -V | tail -n 1)"
jar="$sdk/platforms/android-33/android.jar"
[ -f "$jar" ] || { echo "$jar not found: install platforms;android-33" >&2; exit 1; }
for t in aapt2 d8 zipalign apksigner; do
    [ -e "$bt/$t" ] || { echo "$bt/$t not found" >&2; exit 1; }
done
echo "SDK $sdk, build-tools $(basename "$bt"), application id $app_id, label $label"

work="$out/apk-build"
rm -rf "$work"
mkdir -p "$work/classes" "$work/dex"

# ---- Java: the dialog layer -> classes.dex
javac -source 8 -target 8 -Xlint:-options -cp "$jar" -d "$work/classes" \
    "$repo"/pkg/runtime/modules/libSceVideoOut/android/ps4recomp/*.java
"$bt/d8" --release --min-api 33 --lib "$jar" --output "$work/dex" $(find "$work/classes" -name '*.class')

# ---- Manifest. android.app.lib_name is the library without "lib" and ".so".
cat > "$work/AndroidManifest.xml" <<MANIFEST
<?xml version="1.0" encoding="utf-8"?>
<manifest xmlns:android="http://schemas.android.com/apk/res/android"
    package="$app_id"
    android:versionCode="1"
    android:versionName="1.0">
    <uses-sdk android:minSdkVersion="33" android:targetSdkVersion="33" />
    <uses-feature android:glEsVersion="0x00030000" android:required="true" />
    <uses-feature android:name="android.hardware.vulkan.version" android:version="0x402000" android:required="true" />
    <uses-feature android:name="android.hardware.camera" android:required="false" />
    <uses-feature android:name="android.hardware.touchscreen" android:required="false" />
    <uses-feature android:name="android.hardware.gamepad" android:required="false" />
    <queries>
        <intent>
            <action android:name="android.intent.action.MAIN" />
            <category android:name="android.intent.category.LAUNCHER" />
        </intent>
    </queries>
    <uses-permission android:name="android.permission.MANAGE_EXTERNAL_STORAGE" />
    <uses-permission android:name="android.permission.INTERNET" />
    <uses-permission android:name="android.permission.ACCESS_NETWORK_STATE" />
    <uses-permission android:name="android.permission.ACCESS_WIFI_STATE" />
    <uses-permission android:name="android.permission.CAMERA" />
    <uses-permission android:name="android.permission.RECORD_AUDIO" />
    <uses-permission android:name="android.permission.MODIFY_AUDIO_SETTINGS" />
    <application
        android:label="$xml_label"
        android:hasCode="true"
        android:extractNativeLibs="false"
        android:hardwareAccelerated="true"
        android:appCategory="game"
        android:allowBackup="false">
        <activity
            android:name="android.app.NativeActivity"
            android:label="$xml_label"
            android:exported="true"
            android:launchMode="singleTask"
            android:screenOrientation="sensorLandscape"
            android:theme="@android:style/Theme.NoTitleBar.Fullscreen"
            android:configChanges="orientation|screenSize|smallestScreenSize|screenLayout|keyboard|keyboardHidden|navigation|uiMode|density|colorMode|locale|layoutDirection|fontScale">
            <meta-data android:name="android.app.lib_name" android:value="ps4_app" />
            <intent-filter>
                <action android:name="android.intent.action.MAIN" />
                <category android:name="android.intent.category.LAUNCHER" />
            </intent-filter>
        </activity>
    </application>
</manifest>
MANIFEST

# ---- The APK: manifest (aapt2), then the dex and the library. The library is stored, not
# compressed, and 16 KiB aligned (zipalign -P 16), so the system maps it from the APK.
"$bt/aapt2" link -o "$work/base.apk" -I "$jar" --manifest "$work/AndroidManifest.xml" \
    --min-sdk-version 33 --target-sdk-version 33 --version-code 1 --version-name 1.0
python3 -I - "$work/base.apk" "$work/dex/classes.dex" "$lib" "$work/unaligned.apk" <<'PY'
import sys, zipfile
base, dex, lib, dst = sys.argv[1:5]
with zipfile.ZipFile(base) as src, zipfile.ZipFile(dst, "w") as out:
    for item in src.infolist():
        out.writestr(item, src.read(item.filename))
    out.write(dex, "classes.dex", compress_type=zipfile.ZIP_DEFLATED)
    out.write(lib, "lib/arm64-v8a/libps4_app.so", compress_type=zipfile.ZIP_STORED)
PY
"$bt/zipalign" -f -P 16 4 "$work/unaligned.apk" "$work/aligned.apk"

# ---- Signing
ks="$HOME/.android/ps4recomp.keystore"
if [ ! -f "$ks" ]; then
    mkdir -p "$HOME/.android"
    keytool -genkeypair -keystore "$ks" -storepass android -keypass android -alias ps4recomp \
        -keyalg RSA -keysize 2048 -validity 36500 -dname "CN=PS4Recomp"
fi
rm -f "$apk" "$apk.idsig"
"$bt/apksigner" sign --ks "$ks" --ks-pass pass:android --key-pass pass:android --ks-key-alias ps4recomp \
    --out "$apk" "$work/aligned.apk"
"$bt/apksigner" verify --verbose "$apk"
"$bt/zipalign" -c -P 16 4 "$apk"
ls -l "$apk" "$out/guest_image.bin"
echo "install $apk; the game's files and guest_image.bin go to /sdcard/PS4Recomp/<game>/"
