// SPDX-License-Identifier: GPL-2.0-or-later

package cli

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// androidAPILevel is the Android API level the generated code is built for (the API suffix of
// the NDK clang wrappers). Bionic features newer than this level are not used.
const androidAPILevel = 33

// androidSDKRoots are the places searched for an NDK when no environment variable names one.
var androidSDKRoots = []string{"/opt/android-sdk", "/usr/lib/android-sdk"}

// androidNDK is a located Android NDK clang toolchain.
type androidNDK struct {
	// Root is the NDK directory.
	Root string
	// CC and CXX are the clang wrappers that carry the aarch64 Android target and API level.
	CC, CXX string
}

// locateAndroidNDK finds the NDK from ANDROID_NDK_HOME, ANDROID_NDK_ROOT or ANDROID_NDK, else the
// newest ndk/<version> of ANDROID_HOME, ANDROID_SDK_ROOT or androidSDKRoots.
func locateAndroidNDK() (*androidNDK, error) {
	var roots []string
	for _, env := range []string{"ANDROID_NDK_HOME", "ANDROID_NDK_ROOT", "ANDROID_NDK"} {
		if v := os.Getenv(env); v != "" {
			roots = append(roots, v)
		}
	}
	sdks := slices.Clone(androidSDKRoots)
	for _, env := range []string{"ANDROID_HOME", "ANDROID_SDK_ROOT"} {
		if v := os.Getenv(env); v != "" {
			sdks = append([]string{v}, sdks...)
		}
	}
	for _, sdk := range sdks {
		vers, _ := filepath.Glob(filepath.Join(sdk, "ndk", "*"))
		slices.SortFunc(vers, compareVersionPaths)
		slices.Reverse(vers)
		roots = append(roots, vers...)
	}
	var tried []string
	for _, root := range roots {
		ndk, err := ndkAt(root)
		if err == nil {
			return ndk, nil
		}
		tried = append(tried, root)
	}
	return nil, fmt.Errorf("no Android NDK found (looked in: %s); set ANDROID_NDK_HOME", strings.Join(tried, ", "))
}

// ndkAt returns the toolchain of the NDK at root.
func ndkAt(root string) (*androidNDK, error) {
	hosts, _ := filepath.Glob(filepath.Join(root, "toolchains", "llvm", "prebuilt", "*"))
	for _, host := range hosts {
		cc := filepath.Join(host, "bin", fmt.Sprintf("aarch64-linux-android%d-clang", androidAPILevel))
		cxx := cc + "++"
		if _, err := os.Stat(cc); err != nil {
			continue
		}
		if _, err := os.Stat(cxx); err != nil {
			return nil, errors.New("NDK has no clang++ wrapper")
		}
		return &androidNDK{Root: root, CC: cc, CXX: cxx}, nil
	}
	return nil, fmt.Errorf("%s has no aarch64-linux-android%d-clang", root, androidAPILevel)
}

// compareVersionPaths orders NDK directories by their dotted numeric version name.
func compareVersionPaths(a, b string) int {
	va, vb := strings.Split(filepath.Base(a), "."), strings.Split(filepath.Base(b), ".")
	for i := 0; i < len(va) && i < len(vb); i++ {
		var na, nb int
		fmt.Sscanf(va[i], "%d", &na)
		fmt.Sscanf(vb[i], "%d", &nb)
		if na != nb {
			return na - nb
		}
	}
	return len(va) - len(vb)
}

// androidCFlags are the compile flags of the android-arm64 target, in front of the common ones.
// The generated assembly uses ldapr (FEAT_LRCPC) and axflag (FEAT_FlagM2), so the baseline is
// ARMv8.5-A; every device this port targets (Snapdragon 8 Gen 2 and 8 Elite) has it.
func androidCFlags(hasAsm bool) []string {
	// +aes: PCLMULQDQ is emulated with vmull_p64, which needs the polynomial-multiply (PMULL) extension.
	// -D_GNU_SOURCE: bionic declares the GNU extensions the runtime uses (pthread_getname_np, ...) only under it.
	flags := []string{"-march=armv8.5-a+aes", "-fPIC", "-Wno-unused-command-line-argument", "-D_GNU_SOURCE"}
	if hasAsm {
		flags = append(flags, "-DRECOMP_ARM64_ASM=1")
	}
	return flags
}

// androidLDFlags link the game as the shared library an APK loads. Segments are aligned to 16 KiB
// so that the library loads on devices with 16 KiB pages as well as on 4 KiB ones.
func androidLDFlags(debug bool) []string {
	flags := []string{"-shared", "-Wl,--gc-sections", "-Wl,-z,max-page-size=16384"}
	// PS4_KEEP_SYMBOLS=1 keeps the symbol table (no debug info, so the library hardly grows): scripts/symbolize-profile.py
	// names the hot code of a PS4_PROFILE report from it.
	if !debug && os.Getenv("PS4_KEEP_SYMBOLS") == "" {
		flags = append(flags, "-Wl,-s")
	}
	return append(flags, "-llog", "-landroid", "-lvulkan", "-lcamera2ndk", "-lmediandk", "-lm", "-ldl")
}
