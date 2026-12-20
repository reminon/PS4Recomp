// SPDX-License-Identifier: GPL-2.0-or-later

package target

import "testing"

func TestZeroValueIsDarwin(t *testing.T) {
	var zero Target
	if zero != DarwinARM64 {
		t.Fatalf("zero Target = %v, want %v", zero, DarwinARM64)
	}
}

func TestParseRoundTrip(t *testing.T) {
	for _, n := range Names() {
		got, err := Parse(n)
		if err != nil {
			t.Fatalf("Parse(%q): %v", n, err)
		}
		if got.String() != n {
			t.Errorf("Parse(%q).String() = %q", n, got.String())
		}
	}
	if _, err := Parse("linux-riscv"); err == nil {
		t.Error("Parse of an unknown name succeeded")
	}
}

func TestSpelling(t *testing.T) {
	cases := []struct {
		name string
		got  string
		mach string // DarwinARM64
		elf  string // AndroidARM64
		fn   func(Target) string
	}{
		{"Sym", "", "_recomp_call_shim", "recomp_call_shim", func(x Target) string { return x.Sym("recomp_call_shim") }},
		{"PageHi", "", "_g@PAGE", "g", func(x Target) string { return x.PageHi(x.Sym("g")) }},
		{"PageLo", "", "_g@PAGEOFF", ":lo12:g", func(x Target) string { return x.PageLo(x.Sym("g")) }},
		{"Global", "", ".globl _f", ".globl f\n.hidden f", func(x Target) string { return x.Global(x.Sym("f")) }},
		{"GuestTextSection", "", ".section __TEXT,__recomp_guest,regular,pure_instructions", `.section recomp_guest,"ax",@progbits`, Target.GuestTextSection},
		{"ConstDataSection", "", ".section __DATA,__const", `.section .data.rel.ro,"aw",@progbits`, Target.ConstDataSection},
		{"ZeroFill", "", ".zerofill __DATA,__bss,_z,64,6", ".pushsection .bss,\"aw\",@nobits\n.p2align 6\nz:\n    .zero 64\n.popsection", func(x Target) string { return x.ZeroFill(x.Sym("z"), 64, 6) }},
	}
	for _, c := range cases {
		if got := c.fn(DarwinARM64); got != c.mach {
			t.Errorf("%s on darwin-arm64 = %q, want %q", c.name, got, c.mach)
		}
		if got := c.fn(AndroidARM64); got != c.elf {
			t.Errorf("%s on android-arm64 = %q, want %q", c.name, got, c.elf)
		}
	}
}
