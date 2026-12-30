# Android build scripts, one per game

Each script emits the game's guest executables, compiles them with ninja and packages the APK. It logs
everything (with live progress) to `~/<game>-all.log`.

| Script | Game | Output |
| --- | --- | --- |
| `build-pt.sh` | P.T. | `~/out/pt-android/PT.apk` |
| `build-hm1.sh` | Hotline Miami | `~/out/hm1-android/HM1.apk` |
| `build-hm2.sh` | Hotline Miami 2 | `~/out/hm2-android/HM2.apk` |
| `build-journey.sh` | Journey, Flower and flOw in one APK | `~/out/journey-android/Journey.apk` |
| `build.sh` | Interactive menu: choose one or several games, or `a` for all; `build.sh pt hm1` skips the menu | the chosen games |

The games are read from `~/games/<game>/<title ID>` (set `PS4_GAMES_DIR` to change the folder) and the
output goes to `~/out` (`PS4_OUT_DIR`). A game with a new package is added with a three-line script that
calls `build-single.sh`; a game with several executables follows `build-journey.sh`.

Launcher icons come from `assets/android-icons/<application id>/res`. The single-game scripts for HM1,
HM2 and PT pass an icon id because their short APK titles differ from the asset folder names. Set
`PS4_ANDROID_ICON_RES` to override the resource directory for any game.
