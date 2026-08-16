// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0

// ARM64 IOP (R3000A) recompiler.
//
// This is the first cut, and it is deliberately conservative: each guest
// instruction is compiled into a direct call to the interpreter's handler for
// that opcode, with psxRegs.code / psxRegs.pc / psxRegs.cycle set up inline the
// way execI() would. Semantics therefore come from the interpreter, which is the
// reference implementation, and the win is only from hoisting the work that
// execI() does per instruction at runtime -- the iopMemRead32() fetch, the
// opcode shift, and the dispatch loop -- into compile time.
//
// That is a modest speedup on its own. What it buys is the scaffolding: block
// cache, invalidation and entry/exit are all in place, so individual opcodes can
// be given native ARM64 implementations one at a time, each verified against the
// interpreter, without any further structural work.

#include "arm64/AsmHelpers.h"

#include "BaseblockEx.h"
#include "Config.h"
#include "IopBios.h"
#include "IopHw.h"
#include "IopMem.h"
#include "Memory.h"
#include "R3000A.h"

#include "common/Console.h"
#include "common/HeapArray.h"
#include "common/HostSys.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace a64 = vixl::aarch64;

// Blocks are capped so that a write anywhere in IOP memory only has to
// invalidate a bounded window behind it -- see recClearIOP().
static constexpr u32 MAX_BLOCK_INSTRUCTIONS = 128;
static constexpr u32 MAX_BLOCK_BYTES = MAX_BLOCK_INSTRUCTIONS * 4;

// Enough headroom for the largest block plus its prologue/epilogue.
static constexpr u32 BLOCK_SAFETY_MARGIN = 64 * 1024;

static uptr psxRecLUT[0x10000];
static u32 psxhwLUT[0x10000];

static DynamicHeapArray<BASEBLOCK, 4096> recLutReserve;
static size_t recLutEntries;
static bool extraRam = false;

static BASEBLOCK* recRAM;
static BASEBLOCK* recROM;
static BASEBLOCK* recROM1;
static BASEBLOCK* recROM2;

static u8* recPtr;
static u8* recPtrEnd;

// Set by every compiled block as it returns: non-zero when the block ended on an
// instruction that can redirect control flow, which is the recompiler's
// equivalent of the interpreter's `branch2`.
static u32 s_block_ended_on_branch;

static __fi BASEBLOCK* PSX_GETBLOCK(u32 pc)
{
	return PC_GETBLOCK_(pc, psxRecLUT);
}

// True for any instruction whose handler can change psxRegs.pc. Compiled code
// writes pc before each instruction, so anything that redirects flow has to end
// the block -- otherwise the next instruction would overwrite the new pc.
//
// The default arm ends the block for anything not positively known to be safe.
// Short blocks cost performance; guessing wrong costs correctness.
static bool IsBlockEnd(u32 code)
{
	const u32 op = code >> 26;
	switch (op)
	{
		case 0x00: // SPECIAL
		{
			const u32 funct = code & 0x3F;
			// JR, JALR, SYSCALL, BREAK.
			return (funct == 0x08 || funct == 0x09 || funct == 0x0C || funct == 0x0D);
		}

		case 0x01: // REGIMM: BLTZ / BGEZ / BLTZAL / BGEZAL
		case 0x02: // J
		case 0x03: // JAL
		case 0x04: // BEQ
		case 0x05: // BNE
		case 0x06: // BLEZ
		case 0x07: // BGTZ
			return true;

		// Coprocessor opcodes carry their own branches (BCzF/BCzT) and RFE, so
		// they are not worth decoding further here.
		case 0x10:
		case 0x11:
		case 0x12:
		case 0x13:
			return true;

		default:
			// ALU immediate, loads and stores cannot redirect flow.
			return !((op >= 0x08 && op <= 0x0F) || (op >= 0x20 && op <= 0x26) || (op >= 0x28 && op <= 0x2E));
	}
}

// HI and LO live in the same array as the GPRs, at indices 32 and 33, so the
// same base register addresses all of them.
static constexpr u32 GPR_HI = 32;
static constexpr u32 GPR_LO = 33;

// Holds &psxRegs for the whole block. GPR is at offset 0 and pc/cycle are a few
// hundred bytes in, all well within an immediate offset, so one register reaches
// everything the compiled code touches. It is callee-saved because generated
// code keeps it live across calls into the interpreter and memory handlers.
static const a64::Register& REGS_BASE = a64::x19;

// r0 is hardwired to zero on MIPS: reads yield zero and writes are discarded.
static void recEmitLoadGPR(const a64::Register& dst, const a64::Register& base, u32 reg)
{
	if (reg == 0)
		armAsm->Mov(dst, a64::wzr);
	else
		armAsm->Ldr(dst, a64::MemOperand(base, reg * sizeof(u32)));
}

static void recEmitStoreGPR(const a64::Register& src, const a64::Register& base, u32 reg)
{
	if (reg != 0)
		armAsm->Str(src, a64::MemOperand(base, reg * sizeof(u32)));
}

bool iopRecEmitNativeOp(u32 code, const a64::Register& regs)
{
	const u32 op = code >> 26;
	const u32 rs = (code >> 21) & 0x1F;
	const u32 rt = (code >> 16) & 0x1F;
	const u32 rd = (code >> 11) & 0x1F;
	const u32 shamt = (code >> 6) & 0x1F;
	const u32 funct = code & 0x3F;
	const u32 imm = code & 0xFFFF;
	const s32 simm = static_cast<s16>(imm);

	const a64::Register& base = regs;
	const a64::Register& lhs = RWARG1;
	const a64::Register& rhs = RWARG2;

	switch (op)
	{
		case 0x00: // SPECIAL
		{
			switch (funct)
			{
				case 0x00: // SLL
				case 0x02: // SRL
				case 0x03: // SRA
				{
					if (rd == 0)
						return true; // NOP, and every shift of r0 is one too.

					recEmitLoadGPR(lhs, base, rt);
					if (funct == 0x00)
						armAsm->Lsl(lhs, lhs, shamt);
					else if (funct == 0x02)
						armAsm->Lsr(lhs, lhs, shamt);
					else
						armAsm->Asr(lhs, lhs, shamt);
					recEmitStoreGPR(lhs, base, rd);
					return true;
				}

				case 0x04: // SLLV
				case 0x06: // SRLV
				case 0x07: // SRAV
				{
					if (rd == 0)
						return true;

					recEmitLoadGPR(lhs, base, rt);
					recEmitLoadGPR(rhs, base, rs);
					// AArch64 variable shifts already take the amount modulo 32
					// for a 32-bit operand, which is exactly MIPS' behaviour.
					if (funct == 0x04)
						armAsm->Lsl(lhs, lhs, rhs);
					else if (funct == 0x06)
						armAsm->Lsr(lhs, lhs, rhs);
					else
						armAsm->Asr(lhs, lhs, rhs);
					recEmitStoreGPR(lhs, base, rd);
					return true;
				}

				case 0x21: // ADDU
				case 0x23: // SUBU
				case 0x24: // AND
				case 0x25: // OR
				case 0x26: // XOR
				case 0x27: // NOR
				case 0x2A: // SLT
				case 0x2B: // SLTU
				{
					if (rd == 0)
						return true;

					recEmitLoadGPR(lhs, base, rs);
					recEmitLoadGPR(rhs, base, rt);

					switch (funct)
					{
						case 0x21: armAsm->Add(lhs, lhs, rhs); break;
						case 0x23: armAsm->Sub(lhs, lhs, rhs); break;
						case 0x24: armAsm->And(lhs, lhs, rhs); break;
						case 0x25: armAsm->Orr(lhs, lhs, rhs); break;
						case 0x26: armAsm->Eor(lhs, lhs, rhs); break;
						case 0x27:
							armAsm->Orr(lhs, lhs, rhs);
							armAsm->Mvn(lhs, lhs);
							break;
						case 0x2A:
							armAsm->Cmp(lhs, rhs);
							armAsm->Cset(lhs, a64::lt);
							break;
						case 0x2B:
							armAsm->Cmp(lhs, rhs);
							armAsm->Cset(lhs, a64::lo);
							break;
						default: break;
					}

					recEmitStoreGPR(lhs, base, rd);
					return true;
				}

				case 0x10: // MFHI
				case 0x12: // MFLO
				{
					if (rd == 0)
						return true;

					recEmitLoadGPR(lhs, base, (funct == 0x10) ? GPR_HI : GPR_LO);
					recEmitStoreGPR(lhs, base, rd);
					return true;
				}

				case 0x11: // MTHI
				case 0x13: // MTLO
				{
					recEmitLoadGPR(lhs, base, rs);
					recEmitStoreGPR(lhs, base, (funct == 0x11) ? GPR_HI : GPR_LO);
					return true;
				}

				case 0x18: // MULT
				case 0x19: // MULTU
				{
					recEmitLoadGPR(lhs, base, rs);
					recEmitLoadGPR(rhs, base, rt);

					// One 32x32->64 multiply produces both halves.
					if (funct == 0x18)
						armAsm->Smull(RXARG4, lhs, rhs);
					else
						armAsm->Umull(RXARG4, lhs, rhs);

					recEmitStoreGPR(RWARG4, base, GPR_LO);
					armAsm->Lsr(RXARG4, RXARG4, 32);
					recEmitStoreGPR(RWARG4, base, GPR_HI);
					return true;
				}

				case 0x1A: // DIV
				{
					recEmitLoadGPR(lhs, base, rs);
					recEmitLoadGPR(rhs, base, rt);

					a64::Label divide_by_zero;
					a64::Label overflow;
					a64::Label normal;
					a64::Label done;

					armAsm->Cbz(rhs, &divide_by_zero);

					// INT_MIN / -1 is the other case MIPS defines explicitly.
					// AArch64 SDIV returns INT_MIN rather than trapping, but the
					// remainder would not match, so it is handled separately.
					armAsm->Mov(RWARG4, 0x80000000u);
					armAsm->Cmp(lhs, RWARG4);
					armAsm->B(&normal, a64::ne);
					armAsm->Cmn(rhs, 1); // Z is set when rt == -1
					armAsm->B(&overflow, a64::eq);

					armAsm->bind(&normal);
					armAsm->Sdiv(RWARG4, lhs, rhs);
					recEmitStoreGPR(RWARG4, base, GPR_LO);
					armAsm->Msub(RWARG4, RWARG4, rhs, lhs); // rs - (rs / rt) * rt
					recEmitStoreGPR(RWARG4, base, GPR_HI);
					armAsm->B(&done);

					armAsm->bind(&divide_by_zero);
					// lo = (rs < 0) ? 1 : -1, hi = rs.
					//
					// The -1 goes in `rhs`, which is free here because rt is zero on
					// this path. It must not go in RWRET: that is w0, the same
					// register as RWARG1, so it would overwrite rs before HI is
					// stored.
					armAsm->Cmp(lhs, 0);
					armAsm->Mov(RWARG4, 1);
					armAsm->Mov(rhs, 0xFFFFFFFFu);
					armAsm->Csel(RWARG4, RWARG4, rhs, a64::lt);
					recEmitStoreGPR(RWARG4, base, GPR_LO);
					recEmitStoreGPR(lhs, base, GPR_HI);
					armAsm->B(&done);

					armAsm->bind(&overflow);
					armAsm->Mov(RWARG4, 0x80000000u);
					recEmitStoreGPR(RWARG4, base, GPR_LO);
					recEmitStoreGPR(a64::wzr, base, GPR_HI);

					armAsm->bind(&done);
					return true;
				}

				case 0x1B: // DIVU
				{
					recEmitLoadGPR(lhs, base, rs);
					recEmitLoadGPR(rhs, base, rt);

					a64::Label divide_by_zero;
					a64::Label done;

					armAsm->Cbz(rhs, &divide_by_zero);

					armAsm->Udiv(RWARG4, lhs, rhs);
					recEmitStoreGPR(RWARG4, base, GPR_LO);
					armAsm->Msub(RWARG4, RWARG4, rhs, lhs);
					recEmitStoreGPR(RWARG4, base, GPR_HI);
					armAsm->B(&done);

					armAsm->bind(&divide_by_zero);
					armAsm->Mov(RWARG4, 0xFFFFFFFFu);
					recEmitStoreGPR(RWARG4, base, GPR_LO);
					recEmitStoreGPR(lhs, base, GPR_HI);

					armAsm->bind(&done);
					return true;
				}

				default:
					return false;
			}
		}

		// ADDI (0x08) is deliberately absent: it traps on signed overflow.
		case 0x09: // ADDIU
		case 0x0A: // SLTI
		case 0x0B: // SLTIU
		case 0x0C: // ANDI
		case 0x0D: // ORI
		case 0x0E: // XORI
		{
			if (rt == 0)
				return true;

			recEmitLoadGPR(lhs, base, rs);

			switch (op)
			{
				case 0x09: armAsm->Add(lhs, lhs, simm); break;

				// SLTI/SLTIU both sign-extend the immediate; only the comparison
				// differs, so SLTIU compares a sign-extended value as unsigned.
				case 0x0A:
					armAsm->Mov(rhs, simm);
					armAsm->Cmp(lhs, rhs);
					armAsm->Cset(lhs, a64::lt);
					break;
				case 0x0B:
					armAsm->Mov(rhs, static_cast<u32>(simm));
					armAsm->Cmp(lhs, rhs);
					armAsm->Cset(lhs, a64::lo);
					break;

				// The logical immediates are zero-extended, not sign-extended.
				case 0x0C: armAsm->And(lhs, lhs, imm); break;
				case 0x0D: armAsm->Orr(lhs, lhs, imm); break;
				case 0x0E: armAsm->Eor(lhs, lhs, imm); break;
				default: break;
			}

			recEmitStoreGPR(lhs, base, rt);
			return true;
		}

		case 0x0F: // LUI
		{
			if (rt == 0)
				return true;

			armAsm->Mov(lhs, imm << 16);
			recEmitStoreGPR(lhs, base, rt);
			return true;
		}

		case 0x20: // LB
		case 0x21: // LH
		case 0x23: // LW
		case 0x24: // LBU
		case 0x25: // LHU
		{
			// The read happens even when rt is r0: IOP reads can land on hardware
			// registers with side effects, and the interpreter issues them too.
			recEmitLoadGPR(RWARG1, base, rs);
			armAsm->Add(RWARG1, RWARG1, simm);

			const void* fn;
			switch (op)
			{
				case 0x20:
				case 0x24: fn = reinterpret_cast<const void*>(&iopMemRead8); break;
				case 0x21:
				case 0x25: fn = reinterpret_cast<const void*>(&iopMemRead16); break;
				default: fn = reinterpret_cast<const void*>(&iopMemRead32); break;
			}
			armEmitCall(fn);

			if (rt == 0)
				return true;

			// AAPCS64 leaves the upper bits of a narrow return value unspecified,
			// so the width has to be re-established here rather than assumed.
			switch (op)
			{
				case 0x20: armAsm->Sxtb(RWRET, RWRET); break;
				case 0x21: armAsm->Sxth(RWRET, RWRET); break;
				case 0x24: armAsm->Uxtb(RWRET, RWRET); break;
				case 0x25: armAsm->Uxth(RWRET, RWRET); break;
				default: break; // LW is already a full word.
			}

			recEmitStoreGPR(RWRET, base, rt);
			return true;
		}

		case 0x22: // LWL
		case 0x26: // LWR
		case 0x2A: // SWL
		case 0x2E: // SWR
		{
			// All four read the aligned word containing the address and merge it
			// with the register by a shift derived from the low address bits.
			//
			// The read clobbers every caller-saved register, so the shift is
			// recomputed from rs afterwards. `regs` itself is callee-saved and
			// survives the call.
			const a64::Register& shift = RWARG2;
			const a64::Register& mask = RWARG4;
			const a64::Register& value = a64::w4;
			const a64::Register& inv_shift = a64::w5;

			recEmitLoadGPR(RWARG1, base, rs);
			armAsm->Add(RWARG1, RWARG1, simm);
			armAsm->And(RWARG1, RWARG1, ~3);
			armEmitCall(reinterpret_cast<const void*>(&iopMemRead32));
			// RWRET now holds the aligned word.

			recEmitLoadGPR(shift, base, rs);
			armAsm->Add(shift, shift, simm);
			armAsm->And(shift, shift, 3);
			armAsm->Lsl(shift, shift, 3); // shift = (addr & 3) * 8

			armAsm->Mov(inv_shift, 24);
			armAsm->Sub(inv_shift, inv_shift, shift); // 24 - shift

			if (op == 0x22 || op == 0x26)
			{
				// Loads discard the result when rt is r0, but the read above still
				// happened, matching the interpreter.
				if (rt == 0)
					return true;

				recEmitLoadGPR(value, base, rt);

				if (op == 0x22) // LWL: (rt & (0x00ffffff >> shift)) | (mem << (24 - shift))
				{
					armAsm->Mov(mask, 0x00FFFFFFu);
					armAsm->Lsr(mask, mask, shift);
					armAsm->And(value, value, mask);
					armAsm->Lsl(RWRET, RWRET, inv_shift);
				}
				else // LWR: (rt & (0xffffff00 << (24 - shift))) | (mem >> shift)
				{
					armAsm->Mov(mask, 0xFFFFFF00u);
					armAsm->Lsl(mask, mask, inv_shift);
					armAsm->And(value, value, mask);
					armAsm->Lsr(RWRET, RWRET, shift);
				}

				armAsm->Orr(value, value, RWRET);
				recEmitStoreGPR(value, base, rt);
				return true;
			}

			recEmitLoadGPR(value, base, rt);

			if (op == 0x2A) // SWL: (rt >> (24 - shift)) | (mem & (0xffffff00 << shift))
			{
				armAsm->Mov(mask, 0xFFFFFF00u);
				armAsm->Lsl(mask, mask, shift);
				armAsm->And(RWRET, RWRET, mask);
				armAsm->Lsr(value, value, inv_shift);
			}
			else // SWR: (rt << shift) | (mem & (0x00ffffff >> (24 - shift)))
			{
				armAsm->Mov(mask, 0x00FFFFFFu);
				armAsm->Lsr(mask, mask, inv_shift);
				armAsm->And(RWRET, RWRET, mask);
				armAsm->Lsl(value, value, shift);
			}

			armAsm->Orr(value, value, RWRET);

			// Rebuild the aligned address for the store's first argument. `value`
			// is in w4, which nothing below touches.
			recEmitLoadGPR(RWARG1, base, rs);
			armAsm->Add(RWARG1, RWARG1, simm);
			armAsm->And(RWARG1, RWARG1, ~3);
			armAsm->Mov(RWARG2, value);
			armEmitCall(reinterpret_cast<const void*>(&iopMemWrite32));
			return true;
		}

		case 0x28: // SB
		case 0x29: // SH
		case 0x2B: // SW
		{
			recEmitLoadGPR(RWARG1, base, rs);
			recEmitLoadGPR(RWARG2, base, rt);
			armAsm->Add(RWARG1, RWARG1, simm);

			// Narrowing is the caller's job under AAPCS64, and the interpreter
			// narrows explicitly too.
			const void* fn;
			switch (op)
			{
				case 0x28:
					armAsm->Uxtb(RWARG2, RWARG2);
					fn = reinterpret_cast<const void*>(&iopMemWrite8);
					break;
				case 0x29:
					armAsm->Uxth(RWARG2, RWARG2);
					fn = reinterpret_cast<const void*>(&iopMemWrite16);
					break;
				default:
					fn = reinterpret_cast<const void*>(&iopMemWrite32);
					break;
			}
			armEmitCall(fn);
			return true;
		}

		default:
			return false;
	}
}

// True for instructions that are implemented natively *and* touch nothing but
// the register file. Those never observe psxRegs.pc or psxRegs.cycle, so the
// bookkeeping around them can be deferred and folded into the next instruction
// that does.
//
// Being wrong in the conservative direction only costs a flush that was not
// needed. Being wrong the other way would let a handler read a stale pc, so
// anything not listed here is assumed to need the state up to date --
// PureRegisterOpsAreNativelyImplemented asserts every entry really is native.
bool iopRecOpIsPureRegister(u32 code)
{
	const u32 op = code >> 26;
	switch (op)
	{
		case 0x00: // SPECIAL
		{
			switch (code & 0x3F)
			{
				case 0x00: case 0x02: case 0x03: // SLL, SRL, SRA
				case 0x04: case 0x06: case 0x07: // SLLV, SRLV, SRAV
				case 0x10: case 0x11: case 0x12: case 0x13: // MFHI, MTHI, MFLO, MTLO
				case 0x18: case 0x19: // MULT, MULTU
				case 0x1A: case 0x1B: // DIV, DIVU
				case 0x21: case 0x23: // ADDU, SUBU
				case 0x24: case 0x25: case 0x26: case 0x27: // AND, OR, XOR, NOR
				case 0x2A: case 0x2B: // SLT, SLTU
					return true;
				default:
					return false;
			}
		}

		case 0x09: // ADDIU
		case 0x0A: case 0x0B: // SLTI, SLTIU
		case 0x0C: case 0x0D: case 0x0E: // ANDI, ORI, XORI
		case 0x0F: // LUI
			return true;

		default:
			// Loads and stores are native but call the memory handlers, which can
			// reach hardware registers that read the cycle counter.
			return false;
	}
}

// execI() applies this before executing the instruction at 0x1630. Compiled code
// calls it only for that exact pc, so the check costs nothing everywhere else.
static void iopIrxHackCheck()
{
	if (EmuConfig.CurrentIRX.length() > 3 && iopMemRead32(0x20018) == 0x1F)
		iopMemWrite32(0x20094, 0xbffc0000);
}

// Brings psxRegs.pc and psxRegs.cycle up to date. `pending` counts the
// instructions since the last flush, including the one about to run: execI()
// increments the cycle counter before dispatching, so the current instruction is
// already accounted for by the time its handler executes.
static void recEmitFlushArchState(u32 pc, u32& pending)
{
	armAsm->Mov(RWARG1, pc + 4);
	armAsm->Str(RWARG1, a64::MemOperand(REGS_BASE, offsetof(psxRegisters, pc)));

	if (pending != 0)
	{
		// 64-bit: psxRegs.cycle is a u64, and a 32-bit update would wrap it in
		// about two minutes of emulated time.
		armAsm->Ldr(RXARG2, a64::MemOperand(REGS_BASE, offsetof(psxRegisters, cycle)));
		armAsm->Add(RXARG2, RXARG2, pending);
		armAsm->Str(RXARG2, a64::MemOperand(REGS_BASE, offsetof(psxRegisters, cycle)));
		pending = 0;
	}
}

// Emits the equivalent of one execI() iteration.
static void recEmitInstruction(u32 pc, u32 code, u32& pending_cycles)
{
	if (pc == 0x1630)
		armEmitCall(reinterpret_cast<const void*>(&iopIrxHackCheck));

	// A run of pure-register instructions cannot observe pc or the cycle count, so
	// their bookkeeping is deferred and settled here, in one go, by the first
	// instruction that can.
	if (!iopRecOpIsPureRegister(code))
		recEmitFlushArchState(pc, pending_cycles);

	// Instructions with a native implementation never read psxRegs.code, so the
	// store and the call both disappear for them.
	if (iopRecEmitNativeOp(code, REGS_BASE))
		return;

	// psxRegs.code = code
	armAsm->Mov(RWARG1, code);
	armAsm->Str(RWARG1, a64::MemOperand(REGS_BASE, offsetof(psxRegisters, code)));

	// psxBSC[op]()
	//
	// Loaded indirectly rather than baked in: psxBSC is a mutable table, and
	// binding its current contents at compile time would silently outlive any
	// change to it.
	armMoveAddressToReg(RXVIXLSCRATCH, &psxBSC[code >> 26]);
	armAsm->Ldr(RXVIXLSCRATCH, a64::MemOperand(RXVIXLSCRATCH));
	armAsm->Blr(RXVIXLSCRATCH);
}

// Compiles the block starting at `startpc` and returns its entry point.
static u8* recRecompileBlock(u32 startpc)
{
	armSetAsmPtr(recPtr, static_cast<size_t>(recPtrEnd - recPtr), nullptr);
	u8* const entry = armStartBlock();

	// Blocks are ordinary AAPCS64 functions that call out to handlers, so FP and
	// LR are saved, plus REGS_BASE because the block claims it for its own use.
	// 32 bytes keeps the stack 16-byte aligned.
	armAsm->Stp(a64::x29, a64::lr, a64::MemOperand(a64::sp, -32, a64::PreIndex));
	armAsm->Str(REGS_BASE, a64::MemOperand(a64::sp, 16));
	armMoveAddressToReg(REGS_BASE, &psxRegs);

	u32 pc = startpc;
	bool ended_on_branch = false;

	u32 pending_cycles = 0;

	for (u32 i = 0; i < MAX_BLOCK_INSTRUCTIONS; i++)
	{
		const u32 code = iopMemRead32(pc);

		// Counted before emitting, so a flush inside recEmitInstruction() includes
		// the instruction it is flushing for.
		pending_cycles++;
		recEmitInstruction(pc, code, pending_cycles);
		pc += 4;

		if (IsBlockEnd(code))
		{
			ended_on_branch = true;
			break;
		}

		// Keep 0x1630 at a block boundary is unnecessary -- the hack is emitted
		// inline above -- but a block must not run off the end of its 64KB page,
		// because the LUT maps pages independently.
		if ((pc & 0xFFFF) == 0)
			break;
	}

	// Whatever the trailing run of pure-register instructions accumulated has to
	// be settled before leaving. A block that ended on a branch has already had
	// its pc set by the handler, so only the cycle count is owed; otherwise pc
	// must point at the instruction after the block.
	if (ended_on_branch)
	{
		if (pending_cycles != 0)
		{
			armAsm->Ldr(RXARG2, a64::MemOperand(REGS_BASE, offsetof(psxRegisters, cycle)));
			armAsm->Add(RXARG2, RXARG2, pending_cycles);
			armAsm->Str(RXARG2, a64::MemOperand(REGS_BASE, offsetof(psxRegisters, cycle)));
		}
	}
	else
	{
		// pc - 4 because the loop has already stepped past the last instruction.
		recEmitFlushArchState(pc - 4, pending_cycles);
	}

	armAsm->Mov(RWARG1, ended_on_branch ? 1 : 0);
	armMoveAddressToReg(RXARG2, &s_block_ended_on_branch);
	armAsm->Str(RWARG1, a64::MemOperand(RXARG2));

	armAsm->Ldr(REGS_BASE, a64::MemOperand(a64::sp, 16));
	armAsm->Ldp(a64::x29, a64::lr, a64::MemOperand(a64::sp, 32, a64::PostIndex));
	armAsm->Ret();

	recPtr = armEndBlock();

	PSX_GETBLOCK(startpc)->SetFnptr(reinterpret_cast<uptr>(entry));
	return entry;
}

static void recResetIOP();

static __fi void recExecuteBlockAt(u32 pc)
{
	// Out of room for another block: start over rather than overrun the cache.
	if ((recPtrEnd - recPtr) < static_cast<ptrdiff_t>(BLOCK_SAFETY_MARGIN))
		recResetIOP();

	uptr fnptr = PSX_GETBLOCK(pc)->GetFnptr();
	if (fnptr == 0)
		fnptr = reinterpret_cast<uptr>(recRecompileBlock(pc));

	reinterpret_cast<void (*)()>(fnptr)();
}

static void recReserveRAM()
{
	// One BASEBLOCK per 4-byte-aligned address, since every one of them is a
	// legal branch target.
	recLutEntries = ((Ps2MemSize::ExposedIopRam + Ps2MemSize::Rom + Ps2MemSize::Rom1 + Ps2MemSize::Rom2) / 4);

	if (recLutReserve.size() != recLutEntries)
		recLutReserve.resize(recLutEntries);

	BASEBLOCK* curpos = recLutReserve.data();
	recRAM = curpos;
	curpos += (Ps2MemSize::ExposedIopRam / 4);
	recROM = curpos;
	curpos += (Ps2MemSize::Rom / 4);
	recROM1 = curpos;
	curpos += (Ps2MemSize::Rom1 / 4);
	recROM2 = curpos;
}

static void recReserve()
{
	recPtr = SysMemory::GetIOPRec();
	recPtrEnd = SysMemory::GetIOPRecEnd() - BLOCK_SAFETY_MARGIN;

	recReserveRAM();
}

static void recResetIOP()
{
	DevCon.WriteLn("iR3000A ARM64 recompiler reset.");

	if (CHECK_EXTRAMEM != extraRam)
	{
		recReserveRAM();
		extraRam = !extraRam;
	}

	recPtr = SysMemory::GetIOPRec();

	std::memset(recLutReserve.data(), 0, recLutEntries * sizeof(BASEBLOCK));

	// Anything not backed by RAM or ROM stays pointed at the RAM table; those
	// entries are never reached, because recExecuteBlockAt() is only called for
	// addresses the interpreter would have executed.
	for (int i = 0; i < 0x10000; i++)
		recLUT_SetPage(psxRecLUT, psxhwLUT, recRAM, i, 0, 0);

	// The IOP works in 64KB pages, mirrored at 0x0000, 0x8000 and 0xa000.
	for (int i = 0; i < 0x80; i++)
	{
		const u32 mask = (Ps2MemSize::ExposedIopRam / _64kb) - 1;
		recLUT_SetPage(psxRecLUT, psxhwLUT, recRAM, 0x0000, i, i & mask);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recRAM, 0x8000, i, i & mask);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recRAM, 0xa000, i, i & mask);
	}

	for (int i = 0x1fc0; i < 0x2000; i++)
	{
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM, 0x0000, i, i - 0x1fc0);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM, 0x8000, i, i - 0x1fc0);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM, 0xa000, i, i - 0x1fc0);
	}

	for (int i = 0x1e00; i < 0x1e40; i++)
	{
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM1, 0x0000, i, i - 0x1e00);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM1, 0x8000, i, i - 0x1e00);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM1, 0xa000, i, i - 0x1e00);
	}

	for (int i = 0x1e40; i < 0x1e48; i++)
	{
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM2, 0x0000, i, i - 0x1e40);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM2, 0x8000, i, i - 0x1e40);
		recLUT_SetPage(psxRecLUT, psxhwLUT, recROM2, 0xa000, i, i - 0x1e40);
	}

	s_block_ended_on_branch = 0;
}

// True when a physical IOP address can hold recompiled code. Only RAM and the
// three ROM regions are ever compiled from, and they are the only regions the
// LUT maps to real BASEBLOCK storage.
static bool recAddressCanHoldCode(u32 paddr)
{
	if (paddr < Ps2MemSize::ExposedIopRam)
		return true;
	if (paddr >= 0x1FC00000 && paddr < (0x1FC00000 + Ps2MemSize::Rom))
		return true;
	if (paddr >= 0x1E000000 && paddr < (0x1E000000 + Ps2MemSize::Rom1))
		return true;
	if (paddr >= 0x1E400000 && paddr < (0x1E400000 + Ps2MemSize::Rom2))
		return true;
	return false;
}

static void recClearIOP(u32 addr, u32 size)
{
	// Callers pass raw guest addresses, and not all of them are memory: the DMA
	// paths invalidate using hardware register addresses (CDVD passes
	// HW_DMA3_MADR with a whole sector's worth of instructions). Masking to
	// physical first is what keeps those out of RAM's block table -- unmapped
	// pages resolve through the same recRAM base, so 0x1F801080 would otherwise
	// alias onto RAM offset 0x1080 and null live code on every sector read.
	//
	// It has to be a mask rather than a bounds check, because RAM is mirrored at
	// 0x8xxxxxxx and 0xAxxxxxxx and iopMemWrite32() passes the address unmodified.
	addr &= 0x1FFFFFFF;
	if (!recAddressCanHoldCode(addr))
		return;

	// `size` is a count of instructions. A block starting before `addr` may still
	// cover it, and blocks are capped at MAX_BLOCK_INSTRUCTIONS, so scanning back
	// that far catches every one of them without tracking block extents. Blocks
	// never cross a 64KB page (see the page-boundary break in recRecompileBlock),
	// so the scan can stop at the page edge.
	const u32 end = addr + (size * 4);
	const u32 page_start = addr & ~0xFFFFu;
	const u32 start = std::max(page_start, (addr > MAX_BLOCK_BYTES) ? (addr - MAX_BLOCK_BYTES) : 0u);

	for (u32 pc = start; pc < end; pc += 4)
	{
		// Reading first avoids dirtying a kilobyte of LUT for every guest word
		// written, which is the common case by a wide margin.
		BASEBLOCK* const block = PSX_GETBLOCK(pc);
		if (block->GetFnptr() != 0)
			block->SetFnptr(0);
	}
}

void iopRecTestSetBlock(u32 pc, uptr fnptr)
{
	PSX_GETBLOCK(pc)->SetFnptr(fnptr);
}

uptr iopRecTestGetBlock(u32 pc)
{
	return PSX_GETBLOCK(pc)->GetFnptr();
}

static void recShutdown()
{
	recLutReserve.deallocate();
	recPtr = nullptr;
	recPtrEnd = nullptr;
}

static s32 recExecuteBlock(s32 eeCycles)
{
	psxRegs.iopBreak = 0;
	psxRegs.iopCycleEE = eeCycles;
	u64 lastIOPCycle = 0;

	// Structurally identical to intExecuteBlock(); only the inner loop differs,
	// running compiled blocks instead of execI(). Cycle accounting is left alone
	// so the recompiler cannot drift from the interpreter's timing.
	while (psxRegs.iopCycleEE > 0)
	{
		lastIOPCycle = psxRegs.cycle;

		if ((psxHu32(HW_ICFG) & 8) && ((psxRegs.pc & 0x1fffffffU) == 0xa0 ||
										  (psxRegs.pc & 0x1fffffffU) == 0xb0 ||
										  (psxRegs.pc & 0x1fffffffU) == 0xc0))
		{
			psxBiosCall();
		}

		s_block_ended_on_branch = 0;
		while (!s_block_ended_on_branch)
			recExecuteBlockAt(psxRegs.pc);

		if ((psxHu32(HW_ICFG) & (1 << 3)))
		{
			// F = gcd(PS2CLK, PSXCLK) = 230400
			const u32 cnum = 1280; // PS2CLK / F
			const u32 cdenom = 147; // PSXCLK / F

			const u32 t = ((cnum * (psxRegs.cycle - lastIOPCycle)) + psxRegs.iopCycleEECarry);
			psxRegs.iopCycleEE -= t / cdenom;
			psxRegs.iopCycleEECarry = t % cdenom;
		}
		else
		{
			psxRegs.iopCycleEE -= (psxRegs.cycle - lastIOPCycle) * 8;
		}
	}

	return psxRegs.iopBreak + psxRegs.iopCycleEE;
}

R3000Acpu psxRec = {
	recReserve,
	recResetIOP,
	recExecuteBlock,
	recClearIOP,
	recShutdown};
