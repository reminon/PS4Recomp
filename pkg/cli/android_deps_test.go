// SPDX-License-Identifier: GPL-2.0-or-later

package cli

import (
	"os"
	"path/filepath"
	"slices"
	"testing"
)

func TestFindAndroidDeps(t *testing.T) {
	prefix := t.TempDir()
	for _, dir := range []string{"include", "lib"} {
		if err := os.MkdirAll(filepath.Join(prefix, dir), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	for _, lib := range []string{"freetype", "avutil", "avcodec", "avformat", "curl", "mbedtls", "mbedcrypto", "jpeg"} {
		if err := os.WriteFile(filepath.Join(prefix, "lib", "lib"+lib+".a"), nil, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	t.Setenv(androidDepsEnv, prefix)

	d := findAndroidDeps()
	if d == nil {
		t.Fatal("no deps found under a prefix with include/ and lib/")
	}
	if want := []string{"-I" + filepath.Join(prefix, "include", "freetype2")}; !slices.Equal(d.FreeTypeCflags, want) {
		t.Errorf("FreeType cflags = %v, want %v", d.FreeTypeCflags, want)
	}
	// Only the installed libraries are named, dependents before their dependencies.
	wantFF := []string{
		filepath.Join(prefix, "lib", "libavformat.a"),
		filepath.Join(prefix, "lib", "libavcodec.a"),
		filepath.Join(prefix, "lib", "libavutil.a"),
	}
	if !slices.Equal(d.FFmpegLibs, wantFF) {
		t.Errorf("FFmpeg libs = %v, want %v", d.FFmpegLibs, wantFF)
	}
	wantCommon := []string{
		filepath.Join(prefix, "lib", "libcurl.a"),
		filepath.Join(prefix, "lib", "libmbedtls.a"),
		filepath.Join(prefix, "lib", "libmbedcrypto.a"),
		filepath.Join(prefix, "lib", "libjpeg.a"),
		"-lz",
	}
	if !slices.Equal(d.CommonLibs, wantCommon) {
		t.Errorf("common libs = %v, want %v", d.CommonLibs, wantCommon)
	}
}

func TestFindAndroidDepsMissingPrefix(t *testing.T) {
	t.Setenv(androidDepsEnv, filepath.Join(t.TempDir(), "absent"))
	if d := findAndroidDeps(); d != nil {
		t.Errorf("deps found under a missing prefix: %+v", d)
	}
}
