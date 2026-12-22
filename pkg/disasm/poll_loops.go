package disasm

import "golang.org/x/arch/x86/x86asm"

// A guest that waits for another thread, or for the GPU, often does so in a tight loop that
// reloads one memory word and compares it with a target until it changes:
//
//	spin: mov rcx, [rax]
//	      cmp ecx, ebx
//	      js  spin
//
// Such a loop has no PAUSE, so the spin-wait throttle (recomp_spin_pause) never sees it and the
// thread burns a whole core while it waits. findPollLoops finds these loops so the lifter can
// call the same throttle at their head. The detection only decides where a short, bounded delay
// is inserted: a loop that is not a poll loop would merely run slower, so it is kept narrow.

// maxPollLoopInsts bounds the loop body. Real poll loops are a handful of instructions.
const maxPollLoopInsts = 8

// pollRegFamily maps every x86 general register name onto the register it is a view of
// (AL, AX, EAX and RAX are family 0, ..., R8B, R8W, R8L and R8 family 8).
var pollRegFamily = func() map[x86asm.Reg]int {
	m := make(map[x86asm.Reg]int)
	groups := [][]x86asm.Reg{
		{x86asm.AL, x86asm.CL, x86asm.DL, x86asm.BL, x86asm.SPB, x86asm.BPB, x86asm.SIB, x86asm.DIB,
			x86asm.R8B, x86asm.R9B, x86asm.R10B, x86asm.R11B, x86asm.R12B, x86asm.R13B, x86asm.R14B, x86asm.R15B},
		{x86asm.AX, x86asm.CX, x86asm.DX, x86asm.BX, x86asm.SP, x86asm.BP, x86asm.SI, x86asm.DI,
			x86asm.R8W, x86asm.R9W, x86asm.R10W, x86asm.R11W, x86asm.R12W, x86asm.R13W, x86asm.R14W, x86asm.R15W},
		{x86asm.EAX, x86asm.ECX, x86asm.EDX, x86asm.EBX, x86asm.ESP, x86asm.EBP, x86asm.ESI, x86asm.EDI,
			x86asm.R8L, x86asm.R9L, x86asm.R10L, x86asm.R11L, x86asm.R12L, x86asm.R13L, x86asm.R14L, x86asm.R15L},
		{x86asm.RAX, x86asm.RCX, x86asm.RDX, x86asm.RBX, x86asm.RSP, x86asm.RBP, x86asm.RSI, x86asm.RDI,
			x86asm.R8, x86asm.R9, x86asm.R10, x86asm.R11, x86asm.R12, x86asm.R13, x86asm.R14, x86asm.R15},
	}
	for _, g := range groups {
		for i, r := range g {
			m[r] = i
		}
	}
	m[x86asm.AH], m[x86asm.CH], m[x86asm.DH], m[x86asm.BH] = 0, 1, 2, 3
	return m
}()

func pollFamily(r x86asm.Reg) (int, bool) {
	f, ok := pollRegFamily[r]
	return f, ok
}

// findPollLoops fills fn.PollLoopHeads with the address of the first instruction of every poll
// loop of fn: a backward conditional branch to a short, contiguous run of instructions whose exit
// test compares a value loaded from an address the loop never changes (or the memory word itself)
// with values the loop never changes.
func findPollLoops(fn *Function) {
	var insts []Instruction
	for _, a := range fn.BlockOrder {
		if b := fn.Blocks[a]; b != nil {
			insts = append(insts, b.Insts...)
		}
	}
	index := make(map[uint64]int, len(insts))
	for i, in := range insts {
		index[in.Address] = i
	}
	for j, last := range insts {
		if !isJcc(last.Inst.Op) {
			continue
		}
		rel, ok := last.Inst.Args[0].(x86asm.Rel)
		if !ok {
			continue
		}
		target := uint64(int64(last.Address) + int64(last.Inst.Len) + int64(rel))
		i, ok := index[target]
		if !ok || i >= j || j-i+1 > maxPollLoopInsts {
			continue
		}
		span := insts[i : j+1]
		contiguous := true
		for k := 0; k+1 < len(span); k++ {
			if span[k].Address+uint64(span[k].Inst.Len) != span[k+1].Address {
				contiguous = false
				break
			}
		}
		if !contiguous || !isPollSpan(span) {
			continue
		}
		if fn.PollLoopHeads == nil {
			fn.PollLoopHeads = make(map[uint64]bool)
		}
		fn.PollLoopHeads[target] = true
	}
}

// isPollSpan reports whether span (a contiguous loop body ending in its backward conditional
// branch) is a poll loop.
func isPollSpan(span []Instruction) bool {
	if len(span) < 2 {
		return false
	}
	switch span[len(span)-1].Inst.Op {
	case x86asm.LOOP, x86asm.LOOPE, x86asm.LOOPNE, x86asm.JCXZ, x86asm.JECXZ, x86asm.JRCXZ:
		return false // these change or read RCX themselves
	}
	// writes counts the writes of each register family in the body; loads records, per family,
	// the memory operand of the load that defines it.
	writes := make(map[int]int)
	loads := make(map[int]x86asm.Mem)
	for _, in := range span[:len(span)-1] {
		switch in.Inst.Op {
		case x86asm.NOP, x86asm.CMP, x86asm.TEST:
			continue
		case x86asm.MOV, x86asm.MOVZX, x86asm.MOVSX, x86asm.MOVSXD, x86asm.LEA,
			x86asm.ADD, x86asm.SUB, x86asm.INC, x86asm.DEC, x86asm.AND, x86asm.OR, x86asm.XOR:
			// Only plain data movement and arithmetic: anything that calls, branches, traps,
			// is atomic or writes implicit registers is not a poll loop.
		default:
			return false
		}
		dst, ok := in.Inst.Args[0].(x86asm.Reg)
		if !ok {
			continue // a store to memory
		}
		f, ok := pollFamily(dst)
		if !ok {
			return false
		}
		writes[f]++
		switch in.Inst.Op {
		case x86asm.MOV, x86asm.MOVZX, x86asm.MOVSX, x86asm.MOVSXD:
			if m, isMem := in.Inst.Args[1].(x86asm.Mem); isMem {
				loads[f] = m
			}
		}
	}
	cmp := span[len(span)-2].Inst
	if cmp.Op != x86asm.CMP && cmp.Op != x86asm.TEST {
		return false
	}
	watches := false // the exit test depends on memory that something else may change
	for _, arg := range cmp.Args[:2] {
		switch v := arg.(type) {
		case x86asm.Imm:
		case x86asm.Reg:
			f, ok := pollFamily(v)
			if !ok {
				return false
			}
			if m, isLoad := loads[f]; isLoad {
				if writes[f] != 1 || !pollAddrInvariant(m, writes) {
					return false
				}
				watches = true
			} else if writes[f] != 0 {
				return false
			}
		case x86asm.Mem:
			if !pollAddrInvariant(v, writes) {
				return false
			}
			watches = true
		default:
			return false
		}
	}
	return watches
}

// pollAddrInvariant reports whether the registers addressing m are not written in the loop.
func pollAddrInvariant(m x86asm.Mem, writes map[int]int) bool {
	for _, r := range [...]x86asm.Reg{m.Base, m.Index} {
		if r == 0 || r == x86asm.RIP || r == x86asm.EIP {
			continue
		}
		f, ok := pollFamily(r)
		if !ok || writes[f] != 0 {
			return false
		}
	}
	return true
}
