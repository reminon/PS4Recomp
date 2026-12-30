#!/usr/bin/env bash
# Packages the recompiled game (libps4_app.so, from `ps4-recomp -target android-arm64`) into an
# APK: a NativeActivity whose library is the game, plus the dex of the Java dialog layer
# (pkg/runtime/modules/libSceVideoOut/android/ps4recomp/*.java: dialogs, touch controls, settings menu).
#
#   scripts/build-android-apk.sh <out dir> [game title [name=<out dir>]...]
#
# <out dir> is the directory the CLI wrote libps4_app.so and guest_image.bin to. The game title
# (default: the name of <out dir>) is the app's name on the device, and the APK file and the
# application id are made from it: "Hotline Miami 2" gives <out dir>/Hotline_Miami_2.apk and
# org.ps4recomp.hotline_miami_2, so each game installs as its own app. The APK is signed with a key kept in ~/.android/ps4recomp.keystore (made on first
# use), so every build of it installs over the one before. The game's own files and guest_image.bin
# go to /sdcard/PS4Recomp/<game>/ on the device (see ps4_android_host.c); they are not in the APK.
#
# A game with several executables (a launcher whose menu starts the games with
# sceSystemServiceLoadExec, such as Journey/Flower/flOw) is one APK: the arguments after the title
# add the other executables as name=<out dir>, where name is the file name without extension
# (Journey.elf: journey=<its out dir>). Each becomes its own library, activity and process. The images
# are written next to the launcher's as <out dir>/guest_image.<name>.bin.
#
# Tools: an Android SDK with build-tools and platforms/android-33 (ANDROID_HOME, ANDROID_SDK_ROOT,
# /opt/android-sdk or /usr/lib/android-sdk), a JDK (javac, keytool) and python3.
set -euo pipefail

if [ $# -lt 1 ]; then
    echo "usage: $0 <out dir> [title [name=out dir]...]" >&2
    exit 2
fi
repo="$(cd "$(dirname "$0")/.." && pwd)"
out="$(cd "$1" && pwd)"
label="${2:-$(basename "$out")}"
id_part() { printf '%s' "$1" | tr 'A-Z' 'a-z' | tr -c 'a-z0-9\n' '_' | sed 's/^[0-9_]*//; s/_*$//'; }
name_part="$(id_part "$label")"
[ -n "$name_part" ] || name_part="game"
app_id="org.ps4recomp.$name_part"
# More executables of the game (a launcher that starts them with sceSystemServiceLoadExec) go into the
# same APK as name=<out dir>: each is its own library and activity, in its own process, started by
# the launcher through "/app0/.../<name>.elf". All share the game folder; the image of an extra
# executable is guest_image.<name>.bin there.
shift $(( $# < 2 ? $# : 2 ))
exe_names=()
exe_dirs=()
for spec in "$@"; do
    en="$(id_part "${spec%%=*}")"
    ed="${spec#*=}"
    [ -n "$en" ] && [ "$spec" != "$en" ] && [ -f "$ed/libps4_app.so" ] || { echo "bad executable '$spec': expected name=<out dir with libps4_app.so>" >&2; exit 2; }
    exe_names+=("$en")
    exe_dirs+=("$(cd "$ed" && pwd)")
done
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

# ---- Launcher icons: assets/android-icons/<application id>/res is selected by the game title.
# PS4_ANDROID_ICON_RES can name another res directory for a game whose assets are not in the repo.
icon_res="${PS4_ANDROID_ICON_RES:-$repo/assets/android-icons/$name_part/res}"
link_res=()
icon_attrs=""
if [ -d "$icon_res" ]; then
    "$bt/aapt2" compile --dir "$icon_res" -o "$work/icon-res.zip"
    link_res+=("$work/icon-res.zip")
    icon_attrs='android:icon="@mipmap/ic_launcher" android:roundIcon="@mipmap/ic_launcher_round"'
    echo "launcher icons $icon_res"
else
    echo "no custom launcher icons at $icon_res; using the system default"
fi

# ---- Java: the dialog layer -> classes.dex
mkdir -p "$work/gen/ps4recomp"
for en in ${exe_names[@]+"${exe_names[@]}"}; do
    printf 'package ps4recomp;\npublic class Exe_%s extends android.app.NativeActivity {}\n' "$en" > "$work/gen/ps4recomp/Exe_$en.java"
done
javac -source 8 -target 8 -Xlint:-options -cp "$jar" -d "$work/classes" \
    "$repo"/pkg/runtime/modules/libSceVideoOut/android/ps4recomp/*.java $(find "$work/gen" -name '*.java')
"$bt/d8" --release --min-api 33 --lib "$jar" --output "$work/dex" $(find "$work/classes" -name '*.class')

# ---- Custom Vulkan driver support (libadrenotools, scripts/build-android-adrenotools.sh). Its hook
# libraries must sit in the extracted native library directory, so the libraries are extracted then.
adreno_dir="$repo/3rdparty/adrenotools"
hook_libs=()
extract_libs=false
if [ -f "$adreno_dir/libmain_hook.so" ]; then
    for l in hook_impl main_hook gsl_alloc_hook file_redirect_hook; do hook_libs+=("$adreno_dir/lib$l.so"); done
    extract_libs=true
fi

# ---- Manifest. android.app.lib_name is the library without "lib" and ".so". Each extra executable is an
# activity of its own, in its own process (:name), with its own library.
exe_activities=""
for en in ${exe_names[@]+"${exe_names[@]}"}; do
    exe_activities="$exe_activities        <activity
            android:name=\"ps4recomp.Exe_$en\"
            android:label=\"$xml_label\"
            android:exported=\"false\"
            android:process=\":$en\"
            android:launchMode=\"singleTask\"
            android:screenOrientation=\"sensorLandscape\"
            android:theme=\"@android:style/Theme.NoTitleBar.Fullscreen\"
            android:configChanges=\"orientation|screenSize|smallestScreenSize|screenLayout|keyboard|keyboardHidden|navigation|uiMode|density|colorMode|locale|layoutDirection|fontScale\">
            <meta-data android:name=\"android.app.lib_name\" android:value=\"ps4_$en\" />
        </activity>
"
done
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
    <uses-permission android:name="android.permission.MANAGE_EXTERNAL_STORAGE" />
    <uses-permission android:name="android.permission.INTERNET" />
    <uses-permission android:name="android.permission.ACCESS_NETWORK_STATE" />
    <uses-permission android:name="android.permission.ACCESS_WIFI_STATE" />
    <uses-permission android:name="android.permission.CAMERA" />
    <uses-permission android:name="android.permission.RECORD_AUDIO" />
    <uses-permission android:name="android.permission.MODIFY_AUDIO_SETTINGS" />
    <application
        $icon_attrs
        android:label="$xml_label"
        android:hasCode="true"
        android:extractNativeLibs="$extract_libs"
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
$exe_activities    </application>
</manifest>
MANIFEST

# ---- The APK: manifest (aapt2), then the dex and the library. The library is stored, not
# compressed, and 16 KiB aligned (zipalign -P 16), so the system maps it from the APK.
"$bt/aapt2" link -o "$work/base.apk" -I "$jar" --manifest "$work/AndroidManifest.xml" \
    --min-sdk-version 33 --target-sdk-version 33 --version-code 1 --version-name 1.0 "${link_res[@]}"
# The libraries go into the APK stripped: a build kept with its symbols (PS4_KEEP_SYMBOLS=1, for the
# profiler's symbolizer) carries a symbol table for every recompiled function, and the libraries are
# stored uncompressed. The unstripped originals stay in the out directories.
strip_tool="$(ls "$sdk"/ndk/*/toolchains/llvm/prebuilt/*/bin/llvm-strip 2>/dev/null | sort -V | tail -n 1)"
[ -x "$strip_tool" ] || { echo "llvm-strip not found under $sdk/ndk" >&2; exit 1; }
mkdir -p "$work/stripped"
"$strip_tool" --strip-all -o "$work/stripped/libps4_app.so" "$lib"
lib="$work/stripped/libps4_app.so"
extra_libs=()
for ((i = 0; i < ${#exe_names[@]}; i++)); do
    "$strip_tool" --strip-all -o "$work/stripped/libps4_${exe_names[$i]}.so" "${exe_dirs[$i]}/libps4_app.so"
    extra_libs+=("${exe_names[$i]}" "$work/stripped/libps4_${exe_names[$i]}.so")
done
python3 -I - "$work/base.apk" "$work/dex/classes.dex" "$lib" "$work/unaligned.apk" "${#hook_libs[@]}" ${hook_libs[@]+"${hook_libs[@]}"} ${extra_libs[@]+"${extra_libs[@]}"} <<'PY'
import sys, zipfile, os
base, dex, lib, dst = sys.argv[1:5]
nhook = int(sys.argv[5])
hooks = sys.argv[6:6 + nhook]
extra = sys.argv[6 + nhook:]
with zipfile.ZipFile(base) as src, zipfile.ZipFile(dst, "w") as out:
    for item in src.infolist():
        out.writestr(item, src.read(item.filename))
    out.write(dex, "classes.dex", compress_type=zipfile.ZIP_DEFLATED)
    out.write(lib, "lib/arm64-v8a/libps4_app.so", compress_type=zipfile.ZIP_STORED)
    for path in hooks:
        out.write(path, "lib/arm64-v8a/" + os.path.basename(path), compress_type=zipfile.ZIP_STORED)
    for name, path in zip(extra[0::2], extra[1::2]):
        out.write(path, "lib/arm64-v8a/libps4_%s.so" % name, compress_type=zipfile.ZIP_STORED)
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
# The images of the extra executables are named for the folder they go to.
for ((i = 0; i < ${#exe_names[@]}; i++)); do
    cp -f "${exe_dirs[$i]}/guest_image.bin" "$out/guest_image.${exe_names[$i]}.bin"
done
ls -l "$apk" "$out"/guest_image*.bin
echo "install $apk; the game's files and the guest_image*.bin files go to /sdcard/PS4Recomp/$name_part/"
