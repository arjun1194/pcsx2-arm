// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "codegen_tests.h"

#include "arm64/AsmHelpers.h"

#include <gtest/gtest.h>

namespace a64 = vixl::aarch64;

// Builds a target address at a fixed offset from the code buffer. Nothing ever
// dereferences these -- they only feed displacement calculations -- so they are
// free to point outside the buffer.
static const void* offsetFromBase(void* base, s64 offset)
{
	return reinterpret_cast<const void*>(reinterpret_cast<uintptr_t>(base) + offset);
}

// An address far enough away that no code buffer can be within ADRP or B range
// of it, so the emitters are forced down their fallback paths. Being absolute
// rather than base-relative also keeps the materialised constant deterministic.
static const void* const FAR_ADDRESS = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x0000123456789000ULL));

// B and BL take a 26-bit signed offset in instructions, so the largest
// representable forward jump is ((2^25) - 1) * 4 bytes.
static constexpr s64 MAX_B_RANGE = ((s64(1) << 25) - 1) * 4;

// CBZ/CBNZ and B.cond take a 19-bit signed offset in instructions.
static constexpr s64 MAX_COMPARE_BRANCH_RANGE = ((s64(1) << 18) - 1) * 4;

static bool isB(u32 insn) { return (insn & 0xFC000000u) == 0x14000000u; }
static bool isMovz(u32 insn) { return (insn & 0x7F800000u) == 0x52800000u; }
static bool isBr(u32 insn) { return (insn & 0xFFFFFC1Fu) == 0xD61F0000u; }
static bool isBlr(u32 insn) { return (insn & 0xFFFFFC1Fu) == 0xD63F0000u; }
static bool isAdrp(u32 insn) { return (insn & 0x9F000000u) == 0x90000000u; }

// Confirms the harness itself is wired up correctly: that instructions land in
// the buffer in order and are read back as little-endian 32-bit words.
TEST(ArmCodegenTests, HarnessSanity)
{
	CODEGEN_TEST(armAsm->Nop(), "d503201f");
	CODEGEN_TEST(armAsm->Ret(), "d65f03c0");
	CODEGEN_TEST(armAsm->Mov(a64::x0, a64::x1), "aa0103e0");
	CODEGEN_TEST(armAsm->Add(a64::w0, a64::w1, a64::w2), "0b020020");
	CODEGEN_TEST(armAsm->Ldr(a64::x0, a64::MemOperand(a64::x1)), "f9400020");
	CODEGEN_TEST((armAsm->Nop(), armAsm->Ret()), "d503201f d65f03c0");
}

TEST(ArmCodegenTests, MoveAddressToReg)
{
	// Same page as the (page-aligned) code buffer: ADRP resolves to a zero page
	// displacement and the offset folds into an ADD.
	CODEGEN_TEST(armMoveAddressToReg(a64::x0, base), "90000000");
	CODEGEN_TEST(armMoveAddressToReg(a64::x0, offsetFromBase(base, 0x800)), "90000000 91200000");
	CODEGEN_TEST(armMoveAddressToReg(a64::x1, offsetFromBase(base, 0x800)), "90000001 91200021");

	// Out of ADRP range, so the address is materialised as a full 64-bit constant.
	CODEGEN_TEST(armMoveAddressToReg(a64::x0, FAR_ADDRESS), "d2920000 f2aacf00 f2c24680");
}

TEST(ArmCodegenTests, LoadStorePtr)
{
	// Both route the address through RSCRATCHADDR (x17).
	CODEGEN_TEST(armLoadPtr(a64::x0, offsetFromBase(base, 0x100)), "90000011 91040231 f9400220");
	CODEGEN_TEST(armStorePtr(a64::x0, offsetFromBase(base, 0x100)), "90000011 91040231 f9000220");
}

TEST(ArmCodegenTests, EmitJmp)
{
	CODEGEN_TEST(armEmitJmp(offsetFromBase(base, 64)), "14000010");
	CODEGEN_TEST(armEmitJmp(offsetFromBase(base, -64)), "17fffff0");

	// The furthest target still reachable by a direct branch.
	CODEGEN_TEST(armEmitJmp(offsetFromBase(base, MAX_B_RANGE)), "15ffffff");
}

TEST(ArmCodegenTests, EmitCall)
{
	CODEGEN_TEST(armEmitCall(offsetFromBase(base, 64)), "94000010");
	CODEGEN_TEST(armEmitCall(offsetFromBase(base, -64)), "97fffff0");
	CODEGEN_TEST(armEmitCall(offsetFromBase(base, MAX_B_RANGE)), "95ffffff");
}

// The exact encoding of the out-of-range path depends on the runtime address of
// the code buffer, so these assert on the shape of the sequence instead.
TEST(ArmCodegenTests, EmitJmpFallsBackWhenOutOfRange)
{
	const std::vector<u32> in_range =
		runCodegenWords([](void* base) { armEmitJmp(offsetFromBase(base, MAX_B_RANGE)); });
	ASSERT_EQ(in_range.size(), 1u);
	EXPECT_TRUE(isB(in_range[0]));

	// One instruction further and the direct branch no longer reaches, so the
	// target has to be loaded into a register and jumped to indirectly.
	const std::vector<u32> out_of_range =
		runCodegenWords([](void* base) { armEmitJmp(offsetFromBase(base, MAX_B_RANGE + 4)); });
	ASSERT_GE(out_of_range.size(), 2u);
	EXPECT_TRUE(isMovz(out_of_range.front()));
	EXPECT_TRUE(isBr(out_of_range.back()));

	const std::vector<u32> call_out_of_range =
		runCodegenWords([](void* base) { armEmitCall(offsetFromBase(base, MAX_B_RANGE + 4)); });
	ASSERT_GE(call_out_of_range.size(), 2u);
	EXPECT_TRUE(isMovz(call_out_of_range.front()));
	EXPECT_TRUE(isBlr(call_out_of_range.back()));
}

TEST(ArmCodegenTests, EmitCbnz)
{
	CODEGEN_TEST(armEmitCbnz(a64::w0, offsetFromBase(base, 64)), "35000200");
	CODEGEN_TEST(armEmitCbnz(a64::x0, offsetFromBase(base, 64)), "b5000200");
	CODEGEN_TEST(armEmitCbnz(a64::w0, offsetFromBase(base, MAX_COMPARE_BRANCH_RANGE)), "357fffe0");

	// Past CBNZ's ±1MB reach the condition is inverted and skipped over an
	// unconditional branch, which has far more range.
	CODEGEN_TEST(armEmitCbnz(a64::w0, offsetFromBase(base, 0x200000)), "34000040 1407ffff");
}

TEST(ArmCodegenTests, EmitCondBranch)
{
	CODEGEN_TEST(armEmitCondBranch(a64::eq, offsetFromBase(base, 64)), "54000200");
	CODEGEN_TEST(armEmitCondBranch(a64::ne, offsetFromBase(base, 64)), "54000201");

	// Same inversion trick as CBNZ: EQ becomes NE over a B.
	CODEGEN_TEST(armEmitCondBranch(a64::eq, offsetFromBase(base, 0x200000)), "54000041 1407ffff");
	CODEGEN_TEST(armEmitCondBranch(a64::ne, offsetFromBase(base, 0x200000)), "54000040 1407ffff");
}

// Every recompiled block is entered and left through these, so pin the exact
// layout -- a mismatched pair silently corrupts the host stack.
TEST(ArmCodegenTests, StackFrame)
{
	CODEGEN_TEST(armBeginStackFrame(false),
		"d10243ff a90253f3 a9035bf5 a90463f7 a9056bf9 a90673fb a9077bfd");
	CODEGEN_TEST(armEndStackFrame(false),
		"a9477bfd a94673fb a9456bf9 a94463f7 a9435bf5 a94253f3 910243ff");

	CODEGEN_TEST(armBeginStackFrame(true),
		"d10303ff a90253f3 a9035bf5 a90463f7 a9056bf9 a90673fb a9077bfd "
		"6d0827e8 6d092fea 6d0a37ec 6d0b3fee");
	CODEGEN_TEST(armEndStackFrame(true),
		"6d4b3fee 6d4a37ec 6d492fea 6d4827e8 a9477bfd a94673fb a9456bf9 "
		"a94463f7 a9435bf5 a94253f3 910303ff");
}

TEST(ArmCodegenTests, MemOperandHelpers)
{
	const a64::MemOperand op(a64::x1, 16);

	const a64::MemOperand shifted = armOffsetMemOperand(op, 8);
	EXPECT_TRUE(shifted.GetBaseRegister().Is(a64::x1));
	EXPECT_EQ(shifted.GetOffset(), 24);

	const a64::MemOperand negative = armOffsetMemOperand(op, -32);
	EXPECT_TRUE(negative.GetBaseRegister().Is(a64::x1));
	EXPECT_EQ(negative.GetOffset(), -16);

	// Base register and offset folded into a single ADD.
	CODEGEN_TEST(armGetMemOperandInRegister(a64::x0, a64::MemOperand(a64::x1, 16), 8), "91006020");
	CODEGEN_TEST(armGetMemOperandInRegister(a64::x0, a64::MemOperand(a64::x1, 16)), "91004020");
}

TEST(ArmCodegenTests, EmitVTBL)
{
	// Consecutive source registers can index the table pair directly.
	CODEGEN_TEST(armEmitVTBL(a64::q0, a64::q1, a64::q2, a64::q3), "4e032020");

	// Non-consecutive sources have to be copied into the scratch pair (q30/q31)
	// first, because TBL requires an adjacent register range.
	CODEGEN_TEST(armEmitVTBL(a64::q0, a64::q1, a64::q5, a64::q3), "4ea11c3e 4ea51cbf 4e0323c0");
}

TEST(ArmCodegenTests, RegisterAccessors)
{
	for (unsigned i = 0; i < 31; i++)
	{
		const int n = static_cast<int>(i);
		EXPECT_EQ(armWRegister(n).GetCode(), i);
		EXPECT_TRUE(armWRegister(n).IsW());
		EXPECT_EQ(armXRegister(n).GetCode(), i);
		EXPECT_TRUE(armXRegister(n).IsX());
		EXPECT_EQ(armSRegister(n).GetCode(), i);
		EXPECT_EQ(armDRegister(n).GetCode(), i);
		EXPECT_EQ(armQRegister(n).GetCode(), i);
	}
}

TEST(ArmCodegenTests, CalleeSavedRegisters)
{
	// AAPCS64: x19-x28 are callee-saved, x0-x18 are not.
	for (int i = 0; i < 19; i++)
		EXPECT_FALSE(armIsCalleeSavedRegister(i)) << "x" << i;
	for (int i = 19; i < 29; i++)
		EXPECT_TRUE(armIsCalleeSavedRegister(i)) << "x" << i;
}

TEST(ArmConstantPoolTests, LiteralsAreDeduplicated)
{
	alignas(16) u8 pool_buffer[1024];

	ArmConstantPool pool;
	pool.Init(pool_buffer, sizeof(pool_buffer));

	u8* const first = pool.GetLiteral(UINT64_C(0x1122334455667788));
	ASSERT_NE(first, nullptr);

	// The same value must hand back the same slot rather than allocating again.
	EXPECT_EQ(pool.GetLiteral(UINT64_C(0x1122334455667788)), first);

	u8* const second = pool.GetLiteral(UINT64_C(0x99aabbccddeeff00));
	ASSERT_NE(second, nullptr);
	EXPECT_NE(second, first);

	u64 stored;
	std::memcpy(&stored, first, sizeof(stored));
	EXPECT_EQ(stored, UINT64_C(0x1122334455667788));
	std::memcpy(&stored, second, sizeof(stored));
	EXPECT_EQ(stored, UINT64_C(0x99aabbccddeeff00));

	// Reset drops the dedup table, so the next request starts from the top again.
	pool.Reset();
	EXPECT_EQ(pool.GetLiteral(UINT64_C(0x99aabbccddeeff00)), pool_buffer);

	pool.Destroy();
}

TEST(ArmConstantPoolTests, LiteralAllocationRespectsCapacity)
{
	// The backing array is deliberately larger than the capacity handed to the
	// pool, so that an over-run is caught as a failed expectation here rather
	// than as corruption somewhere else.
	alignas(16) u8 pool_buffer[64];

	ArmConstantPool pool;
	// Room for two 16-byte literals plus 8 bytes of slack. The slack matters: a
	// capacity check that only looks for 8 free bytes, or that ignores the
	// alignment padding in front of the allocation, would admit a third literal
	// and write past the end.
	pool.Init(pool_buffer, 40);

	EXPECT_EQ(pool.GetLiteral(UINT64_C(1)), pool_buffer);
	EXPECT_EQ(pool.GetLiteral(UINT64_C(2)), pool_buffer + 16);
	EXPECT_EQ(pool.GetLiteral(UINT64_C(3)), nullptr);

	// Values already interned are still served once the pool is full.
	EXPECT_EQ(pool.GetLiteral(UINT64_C(2)), pool_buffer + 16);

	pool.Destroy();
}

TEST(ArmConstantPoolTests, JumpTrampolinesAreDeduplicated)
{
	alignas(16) u8 pool_buffer[1024];

	ArmConstantPool pool;
	pool.Init(pool_buffer, sizeof(pool_buffer));

	u8* const first = pool.GetJumpTrampoline(FAR_ADDRESS);
	ASSERT_NE(first, nullptr);
	EXPECT_EQ(pool.GetJumpTrampoline(FAR_ADDRESS), first);

	u8* const second = pool.GetJumpTrampoline(reinterpret_cast<const void*>(uintptr_t(0x000023456789a000ULL)));
	ASSERT_NE(second, nullptr);
	EXPECT_NE(second, first);

	// A trampoline is a materialised address followed by an indirect branch.
	u32 insn;
	std::memcpy(&insn, first, sizeof(insn));
	EXPECT_TRUE(isMovz(insn));

	pool.Destroy();
}

TEST(ArmConstantPoolTests, EmitLoadLiteral)
{
	// The literal lives outside the code buffer, so the ADRP page displacement
	// is not knowable ahead of time -- assert on the shape of the sequence.
	alignas(16) static u8 pool_buffer[1024];
	static ArmConstantPool pool;
	pool.Init(pool_buffer, sizeof(pool_buffer));

	static u8* const literal = pool.GetLiteral(UINT64_C(0x1122334455667788));
	ASSERT_NE(literal, nullptr);

	const std::vector<u32> words =
		runCodegenWords([](void*) { pool.EmitLoadLiteral(a64::x0, literal); });

	ASSERT_GE(words.size(), 2u);
	EXPECT_TRUE(isAdrp(words[0]) || isMovz(words[0]));
	// Final instruction is the load itself, through RXVIXLSCRATCH (x16).
	EXPECT_EQ(words.back() & 0xFFC00000u, 0xF9400000u);

	pool.Destroy();
}
