// SPDX-License-Identifier: GPL-2.0-or-later

package cli

import (
	"os"
	"path/filepath"
)

// androidDepsEnv names the install prefix of the cross-built Android libraries (FreeType, FFmpeg,
// libcurl, mbedTLS and libjpeg-turbo, as static arm64 libraries). When unset the prefix is android-deps/arm64
// under the home directory.
const androidDepsEnv = "PS4RECOMP_ANDROID_DEPS"

// androidDeps are the compile and link flags of the cross-built Android libraries.
type androidDeps struct {
	FreeTypeCflags, FreeTypeLibs []string
	FFmpegCflags, FFmpegLibs     []string
	// CommonLibs are libcurl and the TLS library it links (which also carries the runtime's SHA-1,
	// HMAC and AES), and libjpeg-turbo for the JPEG decoder and encoder.
	CommonLibs []string
}

// findAndroidDeps returns the libraries installed under the Android prefix, or nil when there is
// no prefix. A library that is missing is left out, so a build that does not use it still works.
func findAndroidDeps() *androidDeps {
	prefix := os.Getenv(androidDepsEnv)
	if prefix == "" {
		home, err := os.UserHomeDir()
		if err != nil {
			return nil
		}
		prefix = filepath.Join(home, "android-deps", "arm64")
	}
	include := filepath.Join(prefix, "include")
	if st, err := os.Stat(include); err != nil || !st.IsDir() {
		return nil
	}
	libs := func(names ...string) []string {
		var out []string
		for _, name := range names {
			lib := filepath.Join(prefix, "lib", "lib"+name+".a")
			if _, err := os.Stat(lib); err == nil {
				out = append(out, lib)
			}
		}
		return out
	}
	d := &androidDeps{}
	d.FreeTypeCflags = []string{"-I" + filepath.Join(include, "freetype2")}
	d.FreeTypeLibs = libs("freetype")
	d.FFmpegCflags = []string{"-I" + include}
	// libavformat needs libavcodec, which needs libswresample and libavutil; list dependents first.
	d.FFmpegLibs = libs("avformat", "avcodec", "swscale", "swresample", "avutil")
	d.CommonLibs = append(libs("curl", "mbedtls", "mbedx509", "mbedcrypto", "everest", "p256m", "jpeg"), "-lz")
	return d
}
