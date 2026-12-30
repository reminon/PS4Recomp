#!/usr/bin/env bash
# Builds the HM1 APK. Log: ~/hm1-all.log
exec "$(dirname "$0")/build-single.sh" hm1 CUSA00528 HM1 hotline_miami
