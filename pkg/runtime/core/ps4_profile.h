#ifndef PS4_PROFILE_H
#define PS4_PROFILE_H

// Sampling profiler of the whole process (Android). PS4_PROFILE=<hz> starts it (500 is a good value);
// PS4_PROFILE_SECS=<n> sets the length of a report window (default 15). Every window the log gets the
// share of the samples per module and per thread, and the busiest 16-byte code buckets as module+offset
// (scripts/symbolize-profile.py turns those into function names with the library of a build made with PS4_KEEP_SYMBOLS=1).
// Does nothing where the variable is not set and on other platforms.
void ps4_profile_start(void);

#endif
