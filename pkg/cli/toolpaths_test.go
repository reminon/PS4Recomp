// SPDX-License-Identifier: GPL-2.0-or-later

package cli

import (
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"testing"

	"ps4-recomp/pkg/target"
)

func touch(t *testing.T, path string, mode os.FileMode) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, []byte("x"), mode); err != nil {
		t.Fatal(err)
	}
}

func fakeLook(path string, err error) func(string) (string, error) {
	return func(string) (string, error) { return path, err }
}

func TestNinjaBundledWinsOverPath(t *testing.T) {
	kit := t.TempDir()
	touch(t, filepath.Join(kit, "bin", "ninja"), 0o755)
	if got := ninjaIn([]string{kit}, fakeLook("/usr/bin/ninja", nil)); got != filepath.Join(kit, "bin", "ninja") {
		t.Fatalf("got %q", got)
	}
}

func TestNinjaSiblingBinDir(t *testing.T) {
	kit := t.TempDir()
	touch(t, filepath.Join(kit, "bin", "ninja"), 0o755)
	exeDir := filepath.Join(kit, "libexec")
	if err := os.MkdirAll(exeDir, 0o755); err != nil {
		t.Fatal(err)
	}
	if got := ninjaIn([]string{exeDir}, fakeLook("", errors.New("no"))); got != filepath.Join(exeDir, "..", "bin", "ninja") {
		t.Fatalf("got %q", got)
	}
}

func TestNinjaFallsBackToPath(t *testing.T) {
	if got := ninjaIn([]string{t.TempDir()}, fakeLook("/usr/bin/ninja", nil)); got != "/usr/bin/ninja" {
		t.Fatalf("got %q", got)
	}
	if got := ninjaIn([]string{t.TempDir()}, fakeLook("", errors.New("no"))); got != "" {
		t.Fatalf("got %q, want empty", got)
	}
}

func TestNinjaIgnoresNonExecutable(t *testing.T) {
	kit := t.TempDir()
	touch(t, filepath.Join(kit, "bin", "ninja"), 0o644)
	if got := ninjaIn([]string{kit}, fakeLook("/usr/bin/ninja", nil)); got != "/usr/bin/ninja" {
		t.Fatalf("got %q", got)
	}
}

func noPkgConfig(...string) ([]byte, error) { return nil, errors.New("no pkg-config") }

func TestFreeTypeBundled(t *testing.T) {
	kit := t.TempDir()
	ft := filepath.Join(kit, "3rdparty", "freetype")
	touch(t, filepath.Join(ft, "include", "freetype2", "ft2build.h"), 0o644)
	touch(t, filepath.Join(ft, "lib", "libfreetype.a"), 0o644)
	touch(t, filepath.Join(ft, "lib", "libpng16.a"), 0o644)
	cflags, libs := freeTypeIn([]string{kit}, noPkgConfig, "/nonexistent")
	if want := []string{"-I" + ft + "/include/freetype2"}; !slices.Equal(cflags, want) {
		t.Fatalf("cflags %v, want %v", cflags, want)
	}
	want := []string{ft + "/lib/libfreetype.a", ft + "/lib/libpng16.a", "-lz", "-lbz2"}
	if !slices.Equal(libs, want) {
		t.Fatalf("libs %v, want %v", libs, want)
	}
}

func TestFreeTypeBundledWithoutPNG(t *testing.T) {
	kit := t.TempDir()
	ft := filepath.Join(kit, "3rdparty", "freetype")
	touch(t, filepath.Join(ft, "include", "freetype2", "ft2build.h"), 0o644)
	touch(t, filepath.Join(ft, "lib", "libfreetype.a"), 0o644)
	_, libs := freeTypeIn([]string{kit}, noPkgConfig, "/nonexistent")
	if want := []string{ft + "/lib/libfreetype.a", "-lz", "-lbz2"}; !slices.Equal(libs, want) {
		t.Fatalf("libs %v, want %v", libs, want)
	}
}

func TestFreeTypePkgConfig(t *testing.T) {
	pc := func(args ...string) ([]byte, error) {
		if slices.Contains(args, "--cflags") {
			return []byte("-I/x/include/freetype2 -I/x/include\n"), nil
		}
		return []byte("-L/x/lib -lfreetype\n"), nil
	}
	cflags, libs := freeTypeIn([]string{t.TempDir()}, pc, "/nonexistent")
	if !slices.Equal(cflags, []string{"-I/x/include/freetype2", "-I/x/include"}) || !slices.Equal(libs, []string{"-L/x/lib", "-lfreetype"}) {
		t.Fatalf("got %v %v", cflags, libs)
	}
}

func TestFreeTypeHomebrewAndNone(t *testing.T) {
	brew := t.TempDir()
	if err := os.MkdirAll(filepath.Join(brew, "include", "freetype2"), 0o755); err != nil {
		t.Fatal(err)
	}
	if err := os.MkdirAll(filepath.Join(brew, "lib"), 0o755); err != nil {
		t.Fatal(err)
	}
	cflags, libs := freeTypeIn(nil, noPkgConfig, brew)
	if !slices.Equal(cflags, []string{"-I" + brew + "/include/freetype2"}) || !slices.Equal(libs, []string{"-L" + brew + "/lib", "-lfreetype"}) {
		t.Fatalf("got %v %v", cflags, libs)
	}
	cflags, libs = freeTypeIn(nil, noPkgConfig, "/nonexistent")
	if cflags != nil || libs != nil {
		t.Fatalf("got %v %v, want nil", cflags, libs)
	}
}

func TestShellQuote(t *testing.T) {
	for in, want := range map[string]string{
		"-O3":                   "-O3",
		"-I/w/3rdparty/ft":      "-I/w/3rdparty/ft",
		"-I/A/PS4 Recomp.app/x": "'-I/A/PS4 Recomp.app/x'",
		"it's":                  `'it'\''s'`,
		"":                      "''",
		"$HOME":                 "'$HOME'",
	} {
		if got := shellQuote(in); got != want {
			t.Errorf("shellQuote(%q) = %q, want %q", in, got, want)
		}
	}
}

// Paths may contain a space ("PS4 Recomp.app"): build.ninja must hand each of them to the
// shell as one argument, and escape them in build lines.
func TestNinjaBuildPathsWithSpace(t *testing.T) {
	root := filepath.Join(t.TempDir(), "PS4 Recomp.app")
	outDir := filepath.Join(root, "out dir")
	inc := filepath.Join(root, "engine", "3rdparty", "it's lib")
	src := filepath.Join(outDir, "src a", "x.c")
	touch(t, src, 0o644)
	if err := generateNinjaBuild([]string{src}, outDir, []string{inc}, filepath.Join(outDir, "ps4 app"), target.DarwinARM64, "2", false, false); err != nil {
		t.Fatal(err)
	}
	data, err := os.ReadFile(filepath.Join(outDir, "build.ninja"))
	if err != nil {
		t.Fatal(err)
	}
	text := string(data)
	var cflags string
	for _, line := range strings.Split(text, "\n") {
		if v, ok := strings.CutPrefix(line, "cflags = "); ok {
			cflags = v
		}
	}
	if cflags == "" {
		t.Fatalf("no cflags in build.ninja:\n%s", text)
	}
	// What /bin/sh makes of the expanded variable, one argument per line.
	out, err := exec.Command("/bin/sh", "-c", "printf '%s\\n' "+strings.ReplaceAll(cflags, "$$", "$")).Output()
	if err != nil {
		t.Fatal(err)
	}
	if args := strings.Split(strings.TrimSuffix(string(out), "\n"), "\n"); !slices.Contains(args, "-I"+inc) {
		t.Fatalf("shell arguments %q lack %q", args, "-I"+inc)
	}
	for _, want := range []string{"build src$ a/x.o: compile_c src$ a/x.c\n", "build ps4$ app: link_bin src$ a/x.o", "default ps4$ app\n"} {
		if !strings.Contains(text, want) {
			t.Errorf("build.ninja lacks %q:\n%s", want, text)
		}
	}
}

func TestGenerateNinjaBuildAndroid(t *testing.T) {
	ndk := t.TempDir()
	bin := filepath.Join(ndk, "toolchains", "llvm", "prebuilt", "linux-x86_64", "bin")
	if err := os.MkdirAll(bin, 0o755); err != nil {
		t.Fatal(err)
	}
	cc := filepath.Join(bin, "aarch64-linux-android33-clang")
	for _, f := range []string{cc, cc + "++"} {
		if err := os.WriteFile(f, nil, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	t.Setenv("ANDROID_NDK_HOME", ndk)

	outDir := t.TempDir()
	var srcs []string
	for _, name := range []string{"a.c", "b.s", "c.mm", "d.m"} {
		p := filepath.Join(outDir, name)
		if err := os.WriteFile(p, nil, 0o644); err != nil {
			t.Fatal(err)
		}
		srcs = append(srcs, p)
	}
	if err := generateNinjaBuild(srcs, outDir, nil, filepath.Join(outDir, "libps4_app.so"), target.AndroidARM64, "2", false, false); err != nil {
		t.Fatal(err)
	}
	b, err := os.ReadFile(filepath.Join(outDir, "build.ninja"))
	if err != nil {
		t.Fatal(err)
	}
	got := string(b)
	for _, want := range []string{cc + " -MD", "-march=armv8.5-a", "-fPIC", "-DRECOMP_ARM64_ASM=1", "-shared", "max-page-size=16384", "build a.o: compile_c a.c", "build b.o: compile_s b.s", "build libps4_app.so: link_bin a.o b.o\n"} {
		if !strings.Contains(got, want) {
			t.Errorf("build.ninja lacks %q:\n%s", want, got)
		}
	}
	for _, bad := range []string{"-framework", "apple-darwin", "compile_m", "c.mm", "d.m", "-lcurl"} {
		if strings.Contains(got, bad) {
			t.Errorf("build.ninja holds %q:\n%s", bad, got)
		}
	}
}
