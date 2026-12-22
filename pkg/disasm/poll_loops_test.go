package disasm

import (
	"encoding/hex"
	"testing"

	"golang.org/x/arch/x86/x86asm"
)

// pollHeads decodes the hex-encoded instructions as one block at 0x1000 and returns the poll
// loop heads findPollLoops reports for it.
func pollHeads(t *testing.T, code string) map[uint64]bool {
	t.Helper()
	raw, err := hex.DecodeString(code)
	if err != nil {
		t.Fatal(err)
	}
	const base = 0x1000
	var insts []Instruction
	for off := 0; off < len(raw); {
		inst, err := x86asm.Decode(raw[off:], 64)
		if err != nil {
			t.Fatalf("decode at %d: %v", off, err)
		}
		insts = append(insts, Instruction{Address: base + uint64(off), Inst: inst})
		off += inst.Len
	}
	fn := &Function{
		Blocks:     map[uint64]*BasicBlock{base: {StartAddr: base, Insts: insts}},
		BlockOrder: []uint64{base},
	}
	findPollLoops(fn)
	return fn.PollLoopHeads
}

func TestPollLoops(t *testing.T) {
	tests := []struct {
		name string
		code string
		head bool
	}{
		// spin: mov rcx,[rax]; cmp ecx,ebx; js spin
		{"load and compare", "488b08" + "39d9" + "78f9", true},
		// spin: inc dword [rbp-0xac]; mov rsi,[rax]; cmp esi,edx; js spin (a spin counter)
		{"load, compare and spin counter", "ff8554ffffff" + "488b30" + "39d6" + "78f3", true},
		// spin: cmp dword [rax],ebx; js spin
		{"compare with memory", "3918" + "78fc", true},
		// memset: mov [rdi],al; inc rdi; dec rcx; jne
		{"store loop", "8807" + "48ffc7" + "48ffc9" + "75f6", false},
		// chase: mov rax,[rax]; cmp eax,ecx; js (the address changes every pass)
		{"pointer chase", "488b00" + "39c8" + "78f9", false},
		// mov rcx,[rax]; add ebx,1; cmp ecx,ebx; js (the target changes every pass)
		{"moving target", "488b08" + "83c301" + "39d9" + "78f6", false},
	}
	for _, tc := range tests {
		got := pollHeads(t, tc.code)
		if has := got[0x1000]; has != tc.head {
			t.Errorf("%s: poll loop head reported = %v, want %v", tc.name, has, tc.head)
		}
	}
}
