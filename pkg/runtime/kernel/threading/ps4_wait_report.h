// SPDX-License-Identifier: GPL-2.0-or-later

// Which blocking call each guest thread is in. The blocking shims bracket their wait with
// ps4_wait_begin / ps4_wait_end. With PS4_WAIT_REPORT=<seconds> set (on Android: a line in
// PS4Recomp/env.txt) a reporter thread prints, every <seconds>, for every thread that has
// waited: the wait it is in and for how long, or how long ago its last wait ended, plus how
// many waits it has made. Without the variable both calls return at once.
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void ps4_wait_begin(const char *api, uint64_t obj);
void ps4_wait_end(void);

#ifdef __cplusplus
}
#endif
