// SPDX-License-Identifier: GPL-2.0-or-later

// Package target describes how the generated ARM64 assembly is spelled for an object format and
// platform. The lifter and the emitter write instructions the same way for every target; only the
// symbol names, the page-relative address operands and the section and data directives differ.
package target

import "fmt"

// Target selects the assembly dialect of the generated code. The zero value is DarwinARM64, the
// Mach-O output PS4Recomp produced before targets existed, so code that never picks a target keeps
// its output byte for byte.
type Target struct{ kind kind }

type kind uint8

const (
	kindDarwinARM64 kind = iota
	kindAndroidARM64
)

var (
	// DarwinARM64 is macOS on Apple Silicon: Mach-O, with a leading underscore on every symbol.
	DarwinARM64 = Target{kindDarwinARM64}
	// AndroidARM64 is Android on ARM64: ELF, no symbol prefix, and a shared library as the
	// final product, so symbols defined in generated assembly are hidden.
	AndroidARM64 = Target{kindAndroidARM64}
)

var names = [...]string{kindDarwinARM64: "darwin-arm64", kindAndroidARM64: "android-arm64"}

// Names lists the target names Parse accepts, in a stable order.
func Names() []string { return append([]string(nil), names[:]...) }

// Parse returns the target called name.
func Parse(name string) (Target, error) {
	for k, n := range names {
		if n == name {
			return Target{kind(k)}, nil
		}
	}
	return Target{}, fmt.Errorf("unknown target %q (valid: %v)", name, names)
}

// String returns the name Parse accepts.
func (t Target) String() string { return names[t.kind] }

// IsMachO reports whether the target's object format is Mach-O (otherwise it is ELF).
func (t Target) IsMachO() bool { return t.kind == kindDarwinARM64 }

// SymPrefix is what the toolchain adds in front of a C identifier to form its assembly symbol:
// "_" on Mach-O, nothing on ELF. Generated assembly and the C runtime meet at these symbols.
func (t Target) SymPrefix() string {
	if t.IsMachO() {
		return "_"
	}
	return ""
}

// Sym returns the assembly symbol of the C identifier name.
func (t Target) Sym(name string) string { return t.SymPrefix() + name }

// PageHiSuffix ends the operand of the ADRP that starts a page-relative address:
// "adrp x0, " + sym + PageHiSuffix(). It is empty on ELF, where ADRP takes the bare symbol.
func (t Target) PageHiSuffix() string {
	if t.IsMachO() {
		return "@PAGE"
	}
	return ""
}

// PageLoPrefix and PageLoSuffix wrap the symbol in the ADD that completes the address:
// "add x0, x0, " + PageLoPrefix() + sym + PageLoSuffix().
func (t Target) PageLoPrefix() string {
	if t.IsMachO() {
		return ""
	}
	return ":lo12:"
}

// PageLoSuffix is the part of the low-half operand that follows the symbol; see PageLoPrefix.
func (t Target) PageLoSuffix() string {
	if t.IsMachO() {
		return "@PAGEOFF"
	}
	return ""
}

// PageHi returns the ADRP operand for the assembly symbol sym.
func (t Target) PageHi(sym string) string { return sym + t.PageHiSuffix() }

// PageLo returns the low-half ADD operand for the assembly symbol sym.
func (t Target) PageLo(sym string) string { return t.PageLoPrefix() + sym + t.PageLoSuffix() }

// GuestTextSection returns the directive that starts the section for code that runs with the
// guest registers pinned in host registers. The runtime tells guest code from host code by this
// section's bounds. On ELF the section name is a C identifier, so the linker defines
// __start_recomp_guest and __stop_recomp_guest for it.
func (t Target) GuestTextSection() string {
	if t.IsMachO() {
		return ".section __TEXT,__recomp_guest,regular,pure_instructions"
	}
	return `.section recomp_guest,"ax",@progbits`
}

// ConstDataSection returns the directive that starts read-only data holding relocated addresses
// (the resume tables). A position-independent ELF image needs the loader to relocate it, so the
// section is .data.rel.ro there.
func (t Target) ConstDataSection() string {
	if t.IsMachO() {
		return ".section __DATA,__const"
	}
	return `.section .data.rel.ro,"aw",@progbits`
}

// HiddenDirective returns the directive prefix that hides a global symbol from the dynamic
// symbol table ("" where there is no such step). Assembly symbols of an Android shared library
// must be hidden so that ADRP references to them need no GOT entry or interposition.
func (t Target) HiddenDirective() string {
	if t.IsMachO() {
		return ""
	}
	return ".hidden "
}

// Global returns the directives that export the assembly symbol sym, with no trailing newline.
func (t Target) Global(sym string) string {
	if h := t.HiddenDirective(); h != "" {
		return ".globl " + sym + "\n" + h + sym
	}
	return ".globl " + sym
}

// ZeroFill returns the directives that define sym as size bytes of zeroed data aligned to
// 1<<alignLog2 bytes, with no trailing newline. The current section is unchanged afterwards.
// sym is not exported; use Global for that.
func (t Target) ZeroFill(sym string, size, alignLog2 int) string {
	if t.IsMachO() {
		return fmt.Sprintf(".zerofill __DATA,__bss,%s,%d,%d", sym, size, alignLog2)
	}
	return fmt.Sprintf(".pushsection .bss,\"aw\",@nobits\n.p2align %d\n%s:\n    .zero %d\n.popsection", alignLog2, sym, size)
}
