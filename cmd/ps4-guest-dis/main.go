// ps4-guest-dis prints the x86-64 instructions of a guest ELF or SELF between two addresses.
// It reads the image the same way the recompiler does (SELF containers are unwrapped), so the
// addresses are the guest addresses that the recompiled symbols carry in their names
// (L_fn_0x2ab8a0_loc_0x2abb80 is the guest code at 0x2abb80).
//
// Usage: ps4-guest-dis -elf <file> -start 0x2abb80 -len 0x60 [-start ... -len ...]
package main

import (
	"flag"
	"fmt"
	"os"
	"strconv"

	"ps4-recomp/pkg/elfloader"

	"golang.org/x/arch/x86/x86asm"
)

type rangeFlags []uint64

func (r *rangeFlags) String() string { return fmt.Sprint(*r) }
func (r *rangeFlags) Set(s string) error {
	v, err := strconv.ParseUint(s, 0, 64)
	if err != nil {
		return err
	}
	*r = append(*r, v)
	return nil
}

func main() {
	path := flag.String("elf", "", "guest ELF or SELF")
	var starts, lens rangeFlags
	flag.Var(&starts, "start", "first address (repeatable; pair with -len)")
	flag.Var(&lens, "len", "number of bytes to disassemble (repeatable)")
	flag.Parse()
	if *path == "" || len(starts) == 0 || len(starts) != len(lens) {
		fmt.Fprintln(os.Stderr, "usage: ps4-guest-dis -elf <file> -start <addr> -len <bytes> [-start <addr> -len <bytes> ...]")
		os.Exit(2)
	}
	loaded, err := elfloader.LoadELF(*path)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	for i, start := range starts {
		var seg *elfloader.Segment
		for _, s := range loaded.Segments {
			if start >= s.Vaddr && start < s.Vaddr+uint64(len(s.Data)) {
				seg = s
				break
			}
		}
		if seg == nil {
			fmt.Printf("---- %#x: not in any loaded segment\n", start)
			continue
		}
		fmt.Printf("---- %#x, %#x bytes\n", start, lens[i])
		end := start + lens[i]
		if max := seg.Vaddr + uint64(len(seg.Data)); end > max {
			end = max
		}
		for addr := start; addr < end; {
			code := seg.Data[addr-seg.Vaddr:]
			inst, err := x86asm.Decode(code, 64)
			if err != nil || inst.Len == 0 {
				fmt.Printf("%8x:\t(bad)\n", addr)
				addr++
				continue
			}
			fmt.Printf("%8x:\t%s\n", addr, x86asm.IntelSyntax(inst, addr, nil))
			addr += uint64(inst.Len)
		}
	}
}
