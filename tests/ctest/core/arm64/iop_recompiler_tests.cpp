// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Differential tests for the ARM64 IOP recompiler's native opcodes.
//
// Every instruction that gets a native implementation is run twice from the same
// register state -- once through the interpreter's handler, which is the
// reference, and once through the generated ARM64 code -- and the whole register
// file is compared. That is the only check that actually establishes the native
// path means the same thing as the path it replaces; reading the emitted
// instructions cannot, because the interpreter is the specification.

#include "jit_test_buffer.h"

#include "arm64/AsmHelpers.h"
#include "arm64/iR3000A.h"

#include "IopMem.h"
#include "Memory.h"
#include "R3000A.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>

namespace a64 = vixl::aarch64;
using ArmJitTest::JitBuffer;

namespace
{
	// 34 entries, not 32: HI and LO live at indices 32 and 33 of the same array.
	// Comparing only the first 32 would make every MULT/DIV test vacuous, since
	// those write nowhere else.
	struct GprState
	{
		u32 r[34];
	};

	// The emit callback has to stay captureless.
	u32 s_test_code;

	// The same register a compiled block uses, so the tests exercise the real
	// calling convention rather than an easier one.
	const a64::Register& TEST_REGS_BASE = a64::x19;

	// Mirrors a compiled block's prologue. Native loads and stores call into the
	// memory handlers, which clobbers LR, and the base register has to be both
	// saved and set up because the emitter now expects it live.
	void EmitTestPrologue()
	{
		armAsm->Stp(a64::x29, a64::lr, a64::MemOperand(a64::sp, -32, a64::PreIndex));
		armAsm->Str(TEST_REGS_BASE, a64::MemOperand(a64::sp, 16));
		armMoveAddressToReg(TEST_REGS_BASE, &psxRegs);
	}

	void EmitTestEpilogue()
	{
		armAsm->Ldr(TEST_REGS_BASE, a64::MemOperand(a64::sp, 16));
		armAsm->Ldp(a64::x29, a64::lr, a64::MemOperand(a64::sp, 32, a64::PostIndex));
		armAsm->Ret();
	}

	constexpr u32 EncodeSpecial(u32 rs, u32 rt, u32 rd, u32 shamt, u32 funct)
	{
		return (rs << 21) | (rt << 16) | (rd << 11) | (shamt << 6) | funct;
	}

	constexpr u32 EncodeImmediate(u32 op, u32 rs, u32 rt, u16 imm)
	{
		return (op << 26) | (rs << 21) | (rt << 16) | imm;
	}

	// A spread of values chosen to catch sign handling, boundaries and the
	// hardwired-zero register.
	GprState SeedState()
	{
		GprState s{};
		s.r[0] = 0; // r0 is always zero; the interpreter relies on it.
		s.r[1] = 1;
		s.r[2] = 0xFFFFFFFFu; // -1
		s.r[3] = 0x7FFFFFFFu; // INT_MAX
		s.r[4] = 0x80000000u; // INT_MIN
		s.r[5] = 0xDEADBEEFu;
		s.r[6] = 5;
		s.r[7] = 33; // shift amount above 31, to pin the modulo behaviour
		s.r[8] = 0x0000FFFFu;
		s.r[9] = 0xFFFF0000u;
		s.r[10] = 2;
		for (u32 i = 11; i < 34; i++)
			s.r[i] = 0x1000 + i;
		return s;
	}

	class IopRecompilerTest : public ::testing::Test
	{
	protected:
		void SetUp() override
		{
			if (!m_buffer.Allocate())
				GTEST_SKIP() << "Host did not provide JIT memory; skipping.";

			// psxRegs is a global the emulator owns; leave it as it was found.
			m_saved_regs = psxRegs;
		}

		void TearDown() override { psxRegs = m_saved_regs; }

		void RunInterpreter(u32 code, const GprState& in, GprState& out)
		{
			std::memcpy(psxRegs.GPR.r, in.r, sizeof(in.r));
			psxRegs.code = code;
			psxBSC[code >> 26]();
			std::memcpy(out.r, psxRegs.GPR.r, sizeof(out.r));
		}

		void RunNative(u32 code, const GprState& in, GprState& out)
		{
			s_test_code = code;
			const auto fn = ArmJitTest::Generate<void (*)()>(m_buffer, []() {
				EmitTestPrologue();
				iopRecEmitNativeOp(s_test_code, TEST_REGS_BASE);
				EmitTestEpilogue();
			});

			std::memcpy(psxRegs.GPR.r, in.r, sizeof(in.r));
			fn();
			std::memcpy(out.r, psxRegs.GPR.r, sizeof(out.r));
		}

		void ExpectMatchesInterpreter(u32 code, const GprState& in)
		{
			ASSERT_TRUE(iopRecEmitNativeOpIsSupported(code))
				<< "opcode " << std::hex << code << " has no native implementation";

			GprState interp{};
			GprState native{};
			RunInterpreter(code, in, interp);
			RunNative(code, in, native);

			for (u32 i = 0; i < 34; i++)
			{
				const char* name = (i == 32) ? "HI" : ((i == 33) ? "LO" : "r");
				EXPECT_EQ(native.r[i], interp.r[i])
					<< name << ((i < 32) ? std::to_string(i) : std::string())
					<< " diverged for instruction 0x" << std::hex << code;
			}
		}

		// Emitting into a throwaway block is the only way to ask whether a native
		// implementation exists, since the emitter answers by emitting.
		bool iopRecEmitNativeOpIsSupported(u32 code)
		{
			s_test_code = code;
			bool supported = false;
			s_supported_out = &supported;
			ArmJitTest::Generate<void (*)()>(m_buffer, []() {
				EmitTestPrologue();
				*s_supported_out = iopRecEmitNativeOp(s_test_code, TEST_REGS_BASE);
				EmitTestEpilogue();
			});
			return supported;
		}

		static bool* s_supported_out;

		JitBuffer m_buffer;
		psxRegisters m_saved_regs{};
	};

	bool* IopRecompilerTest::s_supported_out = nullptr;

	// Registers exercised as operands, including r0 in both roles.
	constexpr u32 OPERANDS[] = {0, 1, 2, 3, 4, 5, 7, 9};

	// Loads and stores call into the IOP memory handlers, so they need the memory
	// map. It is built once for the whole binary and released again on the way
	// out: leaving it allocated leaves globals that the emulator normally tears
	// down, and their destructors run against a half-dismantled process at exit.
	struct IopMemoryOwner
	{
		bool ok = false;

		IopMemoryOwner()
		{
			if (!SysMemory::Allocate())
				return;

			iopMemReset();

			// iopMemWrite*() invalidates recompiled code through psxCpu->Clear(),
			// so the provider pointer has to be set even though nothing is being
			// recompiled here. The emulator does this in UpdateCPUImplementations().
			psxCpu = &psxInt;

			// Writes are dropped while the cache-isolate bit is set.
			psxRegs.CP0.n.Status &= ~0x10000u;
			ok = true;
		}

		~IopMemoryOwner()
		{
			if (ok)
				SysMemory::Release();
		}
	};

	bool EnsureIopMemory()
	{
		static const IopMemoryOwner owner;
		return owner.ok;
	}

	// Somewhere inside IOP RAM, clear of the low vectors.
	constexpr u32 TEST_RAM_BASE = 0x00010000;

	// Mirrors MAX_BLOCK_INSTRUCTIONS * 4 in the recompiler.
	constexpr u32 MAX_BLOCK_BYTES_TEST = 128 * 4;
} // namespace

TEST_F(IopRecompilerTest, SpecialArithmeticAndLogicMatchInterpreter)
{
	const GprState seed = SeedState();

	// ADDU, SUBU, AND, OR, XOR, NOR, SLT, SLTU.
	constexpr u32 FUNCTS[] = {0x21, 0x23, 0x24, 0x25, 0x26, 0x27, 0x2A, 0x2B};

	for (u32 funct : FUNCTS)
	{
		for (u32 rs : OPERANDS)
		{
			for (u32 rt : OPERANDS)
			{
				// rd = 20 for the normal case, and r0 to confirm the write is
				// discarded rather than landing in the zero register.
				ExpectMatchesInterpreter(EncodeSpecial(rs, rt, 20, 0, funct), seed);
				ExpectMatchesInterpreter(EncodeSpecial(rs, rt, 0, 0, funct), seed);
			}
		}
	}
}

TEST_F(IopRecompilerTest, ImmediateShiftsMatchInterpreter)
{
	const GprState seed = SeedState();

	// SLL, SRL, SRA.
	constexpr u32 FUNCTS[] = {0x00, 0x02, 0x03};

	for (u32 funct : FUNCTS)
	{
		for (u32 rt : OPERANDS)
		{
			for (u32 shamt : {0u, 1u, 15u, 31u})
			{
				ExpectMatchesInterpreter(EncodeSpecial(0, rt, 20, shamt, funct), seed);
				ExpectMatchesInterpreter(EncodeSpecial(0, rt, 0, shamt, funct), seed);
			}
		}
	}
}

TEST_F(IopRecompilerTest, VariableShiftsMatchInterpreter)
{
	const GprState seed = SeedState();

	// SLLV, SRLV, SRAV. r7 holds 33, which pins the shift-amount modulo.
	constexpr u32 FUNCTS[] = {0x04, 0x06, 0x07};

	for (u32 funct : FUNCTS)
	{
		for (u32 rt : OPERANDS)
		{
			for (u32 rs : OPERANDS)
				ExpectMatchesInterpreter(EncodeSpecial(rs, rt, 20, 0, funct), seed);
		}
	}
}

TEST_F(IopRecompilerTest, ImmediateOpsMatchInterpreter)
{
	const GprState seed = SeedState();

	// ADDIU, SLTI, SLTIU, ANDI, ORI, XORI.
	constexpr u32 OPS[] = {0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E};

	// Includes negative immediates, which the arithmetic forms sign-extend and
	// the logical forms zero-extend -- the easiest thing to get backwards.
	constexpr u16 IMMEDIATES[] = {0x0000, 0x0001, 0x7FFF, 0x8000, 0xFFFF, 0x1234, 0xABCD};

	for (u32 op : OPS)
	{
		for (u32 rs : OPERANDS)
		{
			for (u16 imm : IMMEDIATES)
			{
				ExpectMatchesInterpreter(EncodeImmediate(op, rs, 20, imm), seed);
				ExpectMatchesInterpreter(EncodeImmediate(op, rs, 0, imm), seed);
			}
		}
	}
}

TEST_F(IopRecompilerTest, LuiMatchesInterpreter)
{
	const GprState seed = SeedState();

	for (u16 imm : {u16(0x0000), u16(0x0001), u16(0x8000), u16(0xFFFF), u16(0x1234)})
	{
		ExpectMatchesInterpreter(EncodeImmediate(0x0F, 0, 20, imm), seed);
		ExpectMatchesInterpreter(EncodeImmediate(0x0F, 0, 0, imm), seed);
	}
}

TEST_F(IopRecompilerTest, MultiplyAndHiLoMovesMatchInterpreter)
{
	const GprState seed = SeedState();

	// MULT, MULTU.
	for (u32 funct : {0x18u, 0x19u})
	{
		for (u32 rs : OPERANDS)
		{
			for (u32 rt : OPERANDS)
				ExpectMatchesInterpreter(EncodeSpecial(rs, rt, 0, 0, funct), seed);
		}
	}

	// MFHI, MFLO, MTHI, MTLO. The seed leaves HI/LO at whatever SeedState left
	// in r[32]/r[33], which is enough to tell the two apart.
	for (u32 rd : OPERANDS)
	{
		ExpectMatchesInterpreter(EncodeSpecial(0, 0, rd, 0, 0x10), seed); // MFHI
		ExpectMatchesInterpreter(EncodeSpecial(0, 0, rd, 0, 0x12), seed); // MFLO
	}
	for (u32 rs : OPERANDS)
	{
		ExpectMatchesInterpreter(EncodeSpecial(rs, 0, 0, 0, 0x11), seed); // MTHI
		ExpectMatchesInterpreter(EncodeSpecial(rs, 0, 0, 0, 0x13), seed); // MTLO
	}
}

TEST_F(IopRecompilerTest, DivisionMatchesInterpreterIncludingEdgeCases)
{
	// MIPS defines results for divide-by-zero and for INT_MIN / -1 rather than
	// trapping, and they are not what AArch64's SDIV produces on its own. Each
	// case is seeded explicitly rather than hoped for.
	struct Case
	{
		u32 rs_value;
		u32 rt_value;
		const char* what;
	};

	constexpr Case CASES[] = {
		{100, 7, "positive / positive"},
		{static_cast<u32>(-100), 7, "negative / positive"},
		{100, static_cast<u32>(-7), "positive / negative"},
		{static_cast<u32>(-100), static_cast<u32>(-7), "negative / negative"},
		{0, 5, "zero numerator"},
		{5, 0, "divide by zero, positive"},
		{static_cast<u32>(-5), 0, "divide by zero, negative"},
		{0, 0, "zero divided by zero"},
		{0x80000000u, 0xFFFFFFFFu, "INT_MIN / -1"},
		{0x80000000u, 1, "INT_MIN / 1"},
		{0x7FFFFFFFu, 0xFFFFFFFFu, "INT_MAX / -1"},
		{0xFFFFFFFFu, 0xFFFFFFFFu, "-1 / -1"},
	};

	for (const Case& c : CASES)
	{
		GprState seed = SeedState();
		seed.r[11] = c.rs_value;
		seed.r[12] = c.rt_value;

		SCOPED_TRACE(c.what);
		ExpectMatchesInterpreter(EncodeSpecial(11, 12, 0, 0, 0x1A), seed); // DIV
		ExpectMatchesInterpreter(EncodeSpecial(11, 12, 0, 0, 0x1B), seed); // DIVU
	}
}

TEST_F(IopRecompilerTest, LoadsMatchInterpreter)
{
	if (!EnsureIopMemory())
		GTEST_SKIP() << "Could not allocate IOP memory.";

	// A pattern with the high bit set in every width, so sign versus zero
	// extension is visible in the result.
	iopMemWrite32(TEST_RAM_BASE, 0xF08192A3u);
	iopMemWrite32(TEST_RAM_BASE + 4, 0x01020304u);

	GprState seed = SeedState();
	seed.r[6] = TEST_RAM_BASE;

	// LB, LH, LW, LBU, LHU.
	constexpr u32 OPS[] = {0x20, 0x21, 0x23, 0x24, 0x25};

	for (u32 op : OPS)
	{
		// Byte and halfword loads are exercised at each valid alignment.
		const u32 max_offset = (op == 0x23) ? 4 : ((op == 0x21 || op == 0x25) ? 6 : 7);
		const u32 step = (op == 0x23) ? 4 : ((op == 0x21 || op == 0x25) ? 2 : 1);

		for (u32 offset = 0; offset <= max_offset; offset += step)
		{
			ExpectMatchesInterpreter(EncodeImmediate(op, 6, 20, static_cast<u16>(offset)), seed);

			// rt == r0: the value is discarded, but the read must still happen.
			ExpectMatchesInterpreter(EncodeImmediate(op, 6, 0, static_cast<u16>(offset)), seed);
		}
	}
}

TEST_F(IopRecompilerTest, StoresMatchInterpreter)
{
	if (!EnsureIopMemory())
		GTEST_SKIP() << "Could not allocate IOP memory.";

	GprState seed = SeedState();
	seed.r[6] = TEST_RAM_BASE;

	// SB, SH, SW.
	constexpr u32 OPS[] = {0x28, 0x29, 0x2B};

	for (u32 op : OPS)
	{
		for (u32 rt : OPERANDS)
		{
			const u32 code = EncodeImmediate(op, 6, rt, 0);
			ASSERT_TRUE(iopRecEmitNativeOpIsSupported(code));

			// Run each path from an identical memory state and compare what
			// landed, since the effect of a store is in memory, not registers.
			constexpr u32 SENTINEL = 0x5A5A5A5Au;

			iopMemWrite32(TEST_RAM_BASE, SENTINEL);
			GprState unused{};
			RunInterpreter(code, seed, unused);
			const u32 interp_mem = iopMemRead32(TEST_RAM_BASE);

			iopMemWrite32(TEST_RAM_BASE, SENTINEL);
			RunNative(code, seed, unused);
			const u32 native_mem = iopMemRead32(TEST_RAM_BASE);

			EXPECT_EQ(native_mem, interp_mem)
				<< "memory diverged for instruction 0x" << std::hex << code;
		}
	}
}

TEST_F(IopRecompilerTest, UnalignedLoadsMatchInterpreter)
{
	if (!EnsureIopMemory())
		GTEST_SKIP() << "Could not allocate IOP memory.";

	iopMemWrite32(TEST_RAM_BASE, 0x12345678u);
	iopMemWrite32(TEST_RAM_BASE + 4, 0x9ABCDEF0u);

	GprState seed = SeedState();
	seed.r[6] = TEST_RAM_BASE;

	// LWL and LWR merge into the existing register value, so rt has to start with
	// something recognisable rather than zero.
	seed.r[20] = 0xAABBCCDDu;

	for (u32 op : {0x22u, 0x26u})
	{
		// Every byte alignment selects a different shift.
		for (u32 offset = 0; offset < 8; offset++)
		{
			ExpectMatchesInterpreter(EncodeImmediate(op, 6, 20, static_cast<u16>(offset)), seed);
			ExpectMatchesInterpreter(EncodeImmediate(op, 6, 0, static_cast<u16>(offset)), seed);
		}
	}
}

TEST_F(IopRecompilerTest, UnalignedStoresMatchInterpreter)
{
	if (!EnsureIopMemory())
		GTEST_SKIP() << "Could not allocate IOP memory.";

	GprState seed = SeedState();
	seed.r[6] = TEST_RAM_BASE;
	seed.r[20] = 0xAABBCCDDu;

	for (u32 op : {0x2Au, 0x2Eu})
	{
		for (u32 offset = 0; offset < 8; offset++)
		{
			const u32 code = EncodeImmediate(op, 6, 20, static_cast<u16>(offset));
			ASSERT_TRUE(iopRecEmitNativeOpIsSupported(code));

			// A store merges with what is already in memory, so both runs start
			// from the same two words.
			const auto seed_memory = []() {
				iopMemWrite32(TEST_RAM_BASE, 0x12345678u);
				iopMemWrite32(TEST_RAM_BASE + 4, 0x9ABCDEF0u);
			};

			GprState unused{};

			seed_memory();
			RunInterpreter(code, seed, unused);
			const u32 interp_lo = iopMemRead32(TEST_RAM_BASE);
			const u32 interp_hi = iopMemRead32(TEST_RAM_BASE + 4);

			seed_memory();
			RunNative(code, seed, unused);

			EXPECT_EQ(iopMemRead32(TEST_RAM_BASE), interp_lo)
				<< "memory diverged for instruction 0x" << std::hex << code;
			EXPECT_EQ(iopMemRead32(TEST_RAM_BASE + 4), interp_hi)
				<< "adjacent word diverged for instruction 0x" << std::hex << code;
		}
	}
}

// Invalidation tests. These plant a marker through the same LUT lookup compiled
// code uses, then ask whether psxRec.Clear() removed it.
class IopClearTest : public ::testing::Test
{
protected:
	void SetUp() override
	{
		if (!EnsureIopMemory())
			GTEST_SKIP() << "Could not allocate IOP memory.";

		static bool reserved = []() {
			psxRec.Reserve();
			return true;
		}();
		(void)reserved;
		psxRec.Reset();
	}

	static constexpr uptr MARKER = 0xC0DEC0DEu;
};

TEST_F(IopClearTest, ClearAtRamMirrorInvalidates)
{
	// IOP RAM is mirrored at 0x8xxxxxxx and 0xAxxxxxxx, and iopMemWrite32() passes
	// the address unmasked. Bounding the range instead of masking it would let
	// mirrored writes leave stale code behind -- silent wrong execution.
	for (u32 mirror : {0x00000000u, 0x80000000u, 0xA0000000u})
	{
		iopRecTestSetBlock(0x00001000, MARKER);
		ASSERT_EQ(iopRecTestGetBlock(0x00001000), MARKER);

		psxRec.Clear(mirror + 0x00001000, 1);

		EXPECT_EQ(iopRecTestGetBlock(0x00001000), 0u)
			<< "write through mirror 0x" << std::hex << mirror << " did not invalidate";
	}
}

TEST_F(IopClearTest, ClearAtHardwareAddressLeavesRamIntact)
{
	// The DMA paths invalidate using hardware register addresses -- CDVD passes
	// HW_DMA3_MADR with a whole sector's worth of instructions. Unmapped pages
	// resolve through the same recRAM base, so without a physical-range guard
	// 0x1F801080 aliases onto RAM offset 0x1080 and nulls live code.
	iopRecTestSetBlock(0x00001080, MARKER);
	ASSERT_EQ(iopRecTestGetBlock(0x00001080), MARKER);

	psxRec.Clear(0x1F801080, 512);

	EXPECT_EQ(iopRecTestGetBlock(0x00001080), MARKER)
		<< "a hardware-register invalidation destroyed an unrelated RAM block";
}

TEST_F(IopClearTest, ClearInvalidatesBlockStartingBefore)
{
	// A block starting up to MAX_BLOCK_INSTRUCTIONS before the written word still
	// covers it, so the backscan has to reach that far. Clamping the scan to the
	// containing page must not cut it short in the middle of a page.
	constexpr u32 block_start = 0x00002000;
	iopRecTestSetBlock(block_start, MARKER);

	psxRec.Clear(block_start + (127 * 4), 1);

	EXPECT_EQ(iopRecTestGetBlock(block_start), 0u);
}

TEST_F(IopClearTest, ClearDoesNotReachBeyondTheBackscan)
{
	// The other side of the same bound: a block further back than the cap cannot
	// cover the write, and must survive.
	constexpr u32 block_start = 0x00003000;
	iopRecTestSetBlock(block_start, MARKER);

	psxRec.Clear(block_start + MAX_BLOCK_BYTES_TEST + 4, 1);

	EXPECT_EQ(iopRecTestGetBlock(block_start), MARKER);
}

TEST_F(IopRecompilerTest, PureRegisterOpsAreNativelyImplemented)
{
	// Blocks skip the pc and cycle updates ahead of anything iopRecOpIsPureRegister()
	// accepts. If one of those were not actually implemented natively, it would
	// fall through to an interpreter handler that then read a stale pc -- so every
	// opcode the predicate accepts has to have a native implementation.
	//
	// Sweeping the encoding space is cheap and does not go stale the way a
	// hand-written list would.
	for (u32 op = 0; op < 64; op++)
	{
		for (u32 funct = 0; funct < 64; funct++)
		{
			const u32 code = (op << 26) | (1u << 21) | (2u << 16) | (3u << 11) | funct;
			if (!iopRecOpIsPureRegister(code))
				continue;

			EXPECT_TRUE(iopRecEmitNativeOpIsSupported(code))
				<< "op " << std::hex << op << " funct " << funct
				<< " is treated as pure-register but has no native implementation";

			// And it must genuinely be register-only: no load or store may be here,
			// because those call handlers that can read the cycle counter.
			EXPECT_FALSE(op >= 0x20 && op <= 0x2E)
				<< "op " << std::hex << op << " reaches memory but is treated as pure";
		}

		// Non-SPECIAL opcodes ignore funct, so one pass is enough.
		if (op != 0)
			continue;
	}
}

TEST_F(IopRecompilerTest, TrappingAndMemoryOpsAreNotClaimed)
{
	// ADD, ADDI and SUB trap on signed overflow. Claiming them natively would
	// silently drop the trap, so they have to stay with the interpreter until the
	// overflow path is implemented.
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeImmediate(0x08, 1, 2, 1))); // ADDI
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeSpecial(1, 2, 3, 0, 0x20))); // ADD
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeSpecial(1, 2, 3, 0, 0x22))); // SUB

	// Nor may anything that redirects control flow -- IsBlockEnd() ends the block
	// on these, and a native implementation would have to handle the delay slot.
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeImmediate(0x04, 1, 2, 0))); // BEQ
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeSpecial(1, 0, 0, 0, 0x08))); // JR

}
