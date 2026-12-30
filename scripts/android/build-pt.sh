#!/usr/bin/env bash
# Builds the PT APK. Log: ~/pt-all.log
exec "$(dirname "$0")/build-single.sh" pt CUSA01127 PT p_t
