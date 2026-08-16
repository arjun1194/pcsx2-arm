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

#include "R3000A.h"

#include <gtest/gtest.h>

#include <cstring>

namespace a64 = vixl::aarch64;
using ArmJitTest::JitBuffer;

namespace
{
	struct GprState
	{
		u32 r[32];
	};

	// The emit callback has to stay captureless.
	u32 s_test_code;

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
		for (u32 i = 11; i < 32; i++)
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
				iopRecEmitNativeOp(s_test_code);
				armAsm->Ret();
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

			for (u32 i = 0; i < 32; i++)
			{
				EXPECT_EQ(native.r[i], interp.r[i])
					<< "r" << i << " diverged for instruction 0x" << std::hex << code;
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
				*s_supported_out = iopRecEmitNativeOp(s_test_code);
				armAsm->Ret();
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

TEST_F(IopRecompilerTest, TrappingAndMemoryOpsAreNotClaimed)
{
	// These must fall through to the interpreter. ADD/ADDI/SUB trap on signed
	// overflow, and loads and stores go through the IOP memory handlers; claiming
	// any of them natively would silently drop that behaviour.
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeImmediate(0x08, 1, 2, 1))); // ADDI
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeSpecial(1, 2, 3, 0, 0x20))); // ADD
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeSpecial(1, 2, 3, 0, 0x22))); // SUB
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeImmediate(0x23, 1, 2, 0))); // LW
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeImmediate(0x2B, 1, 2, 0))); // SW

	// Nor may anything that redirects control flow.
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeImmediate(0x04, 1, 2, 0))); // BEQ
	EXPECT_FALSE(iopRecEmitNativeOpIsSupported(EncodeSpecial(1, 0, 0, 0, 0x08))); // JR
}
