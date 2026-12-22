#!/usr/bin/env python3
"""Turns the [ps4-prof] lines of a ps4recomp.log (PS4_PROFILE=<hz> in env.txt) into function names.

usage: symbolize-profile.py <ps4recomp.log> <module>=<unstripped library> [<module>=<library> ...]

The library is the libps4_app.so of an out dir emitted and built with PS4_KEEP_SYMBOLS=1 in the environment of the CLI
(a normal build is stripped); it is the very library that went into the APK, so the offsets of the log match it.
<module> is its name in the log, e.g. libps4_journey.so for the Journey executable of the APK.
"""
import bisect, glob, os, re, subprocess, sys
from collections import defaultdict


def find_nm():
    for base in (os.environ.get("ANDROID_NDK_HOME"), os.environ.get("ANDROID_NDK_ROOT"),
                 *glob.glob(os.path.join(os.environ.get("ANDROID_HOME", "/opt/android-sdk"), "ndk", "*"))):
        if not base:
            continue
        hits = glob.glob(os.path.join(base, "toolchains", "llvm", "prebuilt", "*", "bin", "llvm-nm"))
        if hits:
            return hits[0]
    return "llvm-nm"


def load_symbols(lib):
    out = subprocess.run([find_nm(), "-n", "--defined-only", lib], capture_output=True, text=True, check=True).stdout
    addrs, names = [], []
    for line in out.splitlines():
        parts = line.split(None, 2)
        if len(parts) == 3 and parts[1] in "tTwW":
            addrs.append(int(parts[0], 16))
            names.append(parts[2])
    return addrs, names


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    log, maps = sys.argv[1], dict(a.split("=", 1) for a in sys.argv[2:])
    syms = {m: load_symbols(p) for m, p in maps.items()}
    total = 0
    mod_w = defaultdict(float)
    thr_w = defaultdict(float)
    hot = defaultdict(int)
    hot_thr = defaultdict(int)
    tid_name = {}
    tid_w = defaultdict(float)
    window = 0
    for line in open(log, errors="replace"):
        m = re.match(r"\[ps4-prof\] window \d+ s: (\d+) samples", line)
        if m:
            window = int(m.group(1))
            total += window
            continue
        m = re.match(r"\[ps4-prof\] module (\S+)\s+([\d.]+)%", line)
        if m:
            mod_w[m.group(1)] += float(m.group(2)) * window / 100
            continue
        m = re.match(r"\[ps4-prof\] thread (\d+)\s+(\S+)\s+([\d.]+)%", line)
        if m:
            thr_w[m.group(2)] += float(m.group(3)) * window / 100
            tid_name[int(m.group(1))] = m.group(2)
            tid_w[int(m.group(1))] += float(m.group(3)) * window / 100
            continue
        m = re.match(r"\[ps4-prof\] hot (\S+)\+0x([0-9a-f]+) (\d+)(?: t(\d+))?", line)
        if m:
            hot[(m.group(1), int(m.group(2), 16))] += int(m.group(3))
            if m.group(4):
                hot_thr[(int(m.group(4)), m.group(1), int(m.group(2), 16))] += int(m.group(3))
    if not total:
        print("no [ps4-prof] windows in the log")
        return 1
    print("samples: %d" % total)
    print("\nmodules:")
    for k, v in sorted(mod_w.items(), key=lambda x: -x[1]):
        print("  %-30s %5.1f%%" % (k, 100 * v / total))
    print("\nthreads (all windows; a thread name shared by several threads adds up):")
    for k, v in sorted(thr_w.items(), key=lambda x: -x[1])[:12]:
        print("  %-30s %5.1f%%" % (k, 100 * v / total))
    fn = defaultdict(int)
    for (mod, off), c in hot.items():
        if mod not in syms:
            fn[(mod, "(%s+0x%x)" % (mod, off & ~0xfff))] += c
            continue
        addrs, names = syms[mod]
        i = bisect.bisect_right(addrs, off) - 1
        fn[(mod, names[i] if i >= 0 else "?")] += c
    print("\nhot functions (of the busiest buckets, %% of all samples):")
    for (mod, name), c in sorted(fn.items(), key=lambda x: -x[1])[:50]:
        print("  %5.1f%%  %-26s %s" % (100.0 * c / total, mod, name))
    if hot_thr:
        print("\nper thread (a thread id is one thread; its share of all samples, then its busiest functions):")
        for tid, w in sorted(tid_w.items(), key=lambda x: -x[1])[:6]:
            print("\n  thread %d %s  %5.1f%%" % (tid, tid_name.get(tid, "?"), 100 * w / total))
            tf = defaultdict(int)
            for (t, mod, off), c in hot_thr.items():
                if t != tid:
                    continue
                if mod not in syms:
                    tf[(mod, "(%s+0x%x)" % (mod, off & ~0xfff))] += c
                    continue
                addrs, names = syms[mod]
                i = bisect.bisect_right(addrs, off) - 1
                tf[(mod, names[i] if i >= 0 else "?")] += c
            for (mod, name), c in sorted(tf.items(), key=lambda x: -x[1])[:10]:
                print("    %5.1f%%  %-26s %s" % (100.0 * c / total, mod, name))
    return 0


sys.exit(main())
