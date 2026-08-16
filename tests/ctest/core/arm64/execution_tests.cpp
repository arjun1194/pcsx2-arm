// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

// Encoding tests (codegen_tests_main.cpp) assert on the bytes the ARM64 helpers
// emit. These assert on what those bytes *do*: the code is generated into real
// JIT memory through armStartBlock()/armEndBlock() and then called.
//
// That covers the parts an encoding test cannot reach -- W^X toggling, cache
// maintenance, whether the prologue/epilogue pair actually balances, and whether
// a materialised address is the address that was asked for. On ARM64 the
// instruction cache is not coherent with the data cache, so "the right bytes are
// in memory" and "the right instructions execute" are genuinely different claims.

#include "arm64/AsmHelpers.h"

#include "BaseblockEx.h"
#include "common/HostSys.h"
#include "common/Pcsx2Defs.h"

#include <gtest/gtest.h>

#include <cstring>
#include <iterator>

namespace a64 = vixl::aarch64;

namespace
{
	// A slab of executable memory, mapped the same way SysMemory maps the
	// recompiler code region so that the tests exercise the real mechanism.
	class JitBuffer
	{
	public:
		static constexpr size_t SIZE = __pagesize * 4;

		bool Allocate()
		{
			m_area = SharedMemoryMappingArea::Create(SIZE, true);
			if (!m_area)
				return false;

			m_ptr = m_area->Map(nullptr, 0, m_area->BasePointer(), SIZE, PageAccess_Any());
			return (m_ptr != nullptr);
		}

		~JitBuffer()
		{
			if (m_ptr)
				m_area->Unmap(m_ptr, SIZE, false);
		}

		u8* Ptr() const { return m_ptr; }

	private:
		std::unique_ptr<SharedMemoryMappingArea> m_area;
		u8* m_ptr = nullptr;
	};

	// Generates a block with `emit` and returns it as a callable.
	template <typename Fn>
	Fn Generate(JitBuffer& buffer, void (*emit)())
	{
		armSetAsmPtr(buffer.Ptr(), JitBuffer::SIZE, nullptr);
		u8* const code = armStartBlock();
		emit();
		armEndBlock();

		// armSetAsmPtr() asserts nothing is mid-block, and advances on each block;
		// tests generate one block each, so reset the cursor for the next one.
		return reinterpret_cast<Fn>(code);
	}

	int TestCallee(int a, int b)
	{
		return a + b;
	}

	u32 s_load_target = 0xDEADBEEFu;

	// Emitted-code addresses stashed for armPatchBranch tests, since the emit
	// callbacks have to stay captureless.
	u8* s_branch_site = nullptr;
	u8* s_path_b = nullptr;

	// Stand-in for a recompiler's dispatch tables. Only the first LUT entry is
	// used, so the tests keep every guest pc below 0x10000.
	uptr s_dispatch_lut[4] = {};
	uptr s_block_table[64] = {};
	u32 s_dispatch_pc = 0;
	u8* s_block_one = nullptr;
	u8* s_block_two = nullptr;
	u8* s_block_poison = nullptr;

	// Fills every slot with a block that returns a sentinel, so a dispatch landing
	// on the wrong entry reports a wrong value instead of branching through a null
	// pointer. A miss is otherwise a segfault, which says nothing about where it
	// went wrong.
	void PoisonBlockTable(uptr* table, size_t count)
	{
		for (size_t i = 0; i < count; i++)
			table[i] = reinterpret_cast<uptr>(s_block_poison);
	}

	constexpr int POISON_RESULT = 99;

	u8* s_exit_point = nullptr;

	// Fixture so a failure to obtain JIT memory is reported once, clearly, rather
	// than as a crash inside generated code.
	class ArmExecutionTest : public ::testing::Test
	{
	protected:
		void SetUp() override
		{
			if (!m_buffer.Allocate())
				GTEST_SKIP() << "Host did not provide JIT memory; skipping execution tests.";
		}

		JitBuffer m_buffer;
	};
} // namespace

TEST_F(ArmExecutionTest, GeneratedCodeRuns)
{
	// The narrowest possible claim: bytes written through the block API are
	// reachable, cache-coherent, and execute.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armAsm->Mov(RWRET, 42);
		armAsm->Ret();
	});

	EXPECT_EQ(fn(), 42);
}

TEST_F(ArmExecutionTest, StackFrameBalances)
{
	// A prologue/epilogue that does not balance corrupts SP or loses LR, and the
	// return goes somewhere arbitrary. Encoding tests pin the instructions; only
	// running them proves the pair agrees.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armBeginStackFrame(false);
		armAsm->Mov(a64::w19, 42);
		armAsm->Mov(RWRET, a64::w19);
		armEndStackFrame(false);
		armAsm->Ret();
	});

	EXPECT_EQ(fn(), 42);
}

TEST_F(ArmExecutionTest, StackFrameBalancesWithFPRs)
{
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armBeginStackFrame(true);
		armAsm->Mov(RWRET, 42);
		armEndStackFrame(true);
		armAsm->Ret();
	});

	EXPECT_EQ(fn(), 42);
}

TEST_F(ArmExecutionTest, StackFramePreservesCalleeSavedRegisters)
{
	// AAPCS64 requires x19-x28 to survive a call. Nested frames keep the check
	// entirely inside generated code: the outer frame protects the C++ caller's
	// registers, and the inner one is the pair actually under test.
	// Each register gets a *distinct* seed. Using one shared value would let a
	// register restored from the wrong stack slot still compare equal, which makes
	// the test pass against a broken epilogue.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armBeginStackFrame(false);

		for (int i = 19; i <= 28; i++)
			armAsm->Mov(armWRegister(i), 0x100 + i);

		armBeginStackFrame(false);
		for (int i = 19; i <= 28; i++)
			armAsm->Mov(armWRegister(i), 0xBADBEEF);
		armEndStackFrame(false);

		// Accumulate the difference from each expected value, so any register that
		// came back from the wrong slot leaves a non-zero result.
		armAsm->Mov(RWRET, a64::wzr);
		for (int i = 19; i <= 28; i++)
		{
			armAsm->Mov(RWARG2, 0x100 + i);
			armAsm->Eor(RWARG2, armWRegister(i), RWARG2);
			armAsm->Orr(RWRET, RWRET, RWARG2);
		}

		armEndStackFrame(false);
		armAsm->Ret();
	});

	// Zero means every callee-saved register came back exactly as it went in.
	EXPECT_EQ(fn(), 0);
}

TEST_F(ArmExecutionTest, MoveAddressToRegProducesTheRightAddress)
{
	// This is the one that matters most: armMoveAddressToReg() picks between an
	// ADRP+ADD pair and a full 64-bit materialisation based on range, and an
	// off-by-one in the page arithmetic yields a plausible-looking wrong pointer.
	s_load_target = 0xDEADBEEFu;

	const auto fn = Generate<u32 (*)()>(m_buffer, []() {
		armMoveAddressToReg(RXARG1, &s_load_target);
		armAsm->Ldr(RWRET, a64::MemOperand(RXARG1));
		armAsm->Ret();
	});

	EXPECT_EQ(fn(), 0xDEADBEEFu);
}

TEST_F(ArmExecutionTest, LoadAndStorePtrRoundTrip)
{
	s_load_target = 0;

	const auto fn = Generate<u32 (*)()>(m_buffer, []() {
		armAsm->Mov(RWARG1, 0x1234);
		armStorePtr(RWARG1, &s_load_target);
		armLoadPtr(RWRET, &s_load_target);
		armAsm->Ret();
	});

	EXPECT_EQ(fn(), 0x1234u);
	EXPECT_EQ(s_load_target, 0x1234u);
}

TEST_F(ArmExecutionTest, EmitCallReachesItsTarget)
{
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		// The frame is what preserves LR across the call.
		armBeginStackFrame(false);
		armAsm->Mov(RWARG1, 20);
		armAsm->Mov(RWARG2, 22);
		armEmitCall(reinterpret_cast<const void*>(&TestCallee));
		armEndStackFrame(false);
		armAsm->Ret();
	});

	EXPECT_EQ(fn(), 42);
}

TEST_F(ArmExecutionTest, CondBranchTakesBothPaths)
{
	// armEmitCondBranch() takes an absolute target, so emit the taken path first
	// and branch backwards to its recorded address. Returns 2 for a non-zero
	// argument and 1 for zero.
	const auto fn = Generate<int (*)(int)>(m_buffer, []() {
		a64::Label skip;
		armAsm->B(&skip);

		u8* const taken = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 2);
		armAsm->Ret();

		armAsm->bind(&skip);
		armAsm->Cmp(RWARG1, 0);
		armEmitCondBranch(a64::ne, taken);
		armAsm->Mov(RWRET, 1);
		armAsm->Ret();
	});

	EXPECT_EQ(fn(0), 1);
	EXPECT_EQ(fn(7), 2);
}

TEST_F(ArmExecutionTest, BlockDispatchReachesTheBlockForThePC)
{
	// Entry is the dispatch sequence itself; the two blocks are emitted after it
	// and reached only through the LUT. Because dispatch tail-jumps, each block's
	// own RET returns straight to this caller.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armEmitBlockDispatch(&s_dispatch_pc, s_dispatch_lut);

		s_block_one = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 11);
		armAsm->Ret();

		s_block_two = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 22);
		armAsm->Ret();

		s_block_poison = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, POISON_RESULT);
		armAsm->Ret();
	});

	s_dispatch_lut[0] = reinterpret_cast<uptr>(s_block_table);
	PoisonBlockTable(s_block_table, std::size(s_block_table));
	s_block_table[0x40 >> 2] = reinterpret_cast<uptr>(s_block_one);
	s_block_table[0x80 >> 2] = reinterpret_cast<uptr>(s_block_two);

	// Two different guest pcs must select two different blocks -- with only one
	// entry populated the index arithmetic could be wrong and still look right.
	s_dispatch_pc = 0x40;
	EXPECT_EQ(fn(), 11);

	s_dispatch_pc = 0x80;
	EXPECT_EQ(fn(), 22);
}

TEST_F(ArmExecutionTest, BlockDispatchUsesTheHighBitsOfThePC)
{
	// The upper 16 bits select the LUT page. Bias the second page's base so that
	// indexing it by (pc >> 2) lands on the same table slot, which is how the
	// recompilers' LUTs are set up.
	static uptr second_page_table[64] = {};

	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armEmitBlockDispatch(&s_dispatch_pc, s_dispatch_lut);

		s_block_one = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 11);
		armAsm->Ret();

		s_block_two = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 22);
		armAsm->Ret();

		s_block_poison = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, POISON_RESULT);
		armAsm->Ret();
	});

	s_dispatch_lut[0] = reinterpret_cast<uptr>(s_block_table);
	PoisonBlockTable(s_block_table, std::size(s_block_table));
	PoisonBlockTable(second_page_table, std::size(second_page_table));
	s_block_table[0x40 >> 2] = reinterpret_cast<uptr>(s_block_one);

	// Page 1 covers pc 0x10000..0x1FFFF, so bias its base back by that page's
	// worth of entries.
	s_dispatch_lut[1] = reinterpret_cast<uptr>(second_page_table) - ((0x10000 >> 2) * sizeof(uptr));
	second_page_table[0x40 >> 2] = reinterpret_cast<uptr>(s_block_two);

	s_dispatch_pc = 0x40;
	EXPECT_EQ(fn(), 11);

	s_dispatch_pc = 0x10040;
	EXPECT_EQ(fn(), 22);
}

TEST_F(ArmExecutionTest, BlockDispatchMatchesRecLUTConvention)
{
	// The dispatch tests above use a hand-built table, which only proves the
	// generated code is self-consistent. This one builds the table with the
	// recompilers' own recLUT_SetPage() and cross-checks the generated lookup
	// against PC_GETBLOCK_, so the ARM64 codegen is pinned to the real convention
	// rather than to my reading of it.
	//
	// One 64KB guest page holds 16384 instructions, hence one BASEBLOCK each.
	static constexpr u32 ENTRIES_PER_PAGE = _64kb / 4;
	static uptr lut[0x10000] = {};
	static BASEBLOCK blocks[ENTRIES_PER_PAGE] = {};

	// Map guest page 1 (pc 0x10000-0x1FFFF) onto physical page 0, the way the IOP
	// mirrors RAM. mappage != page, so the entry carries a non-zero bias.
	recLUT_SetPage(lut, nullptr, blocks, 0x0000, 1, 0);

	// Guest pc 0x10040 is offset 0x40 into the page, so entry 0x40/4.
	constexpr u32 guest_pc = 0x10040;
	ASSERT_EQ(PC_GETBLOCK_(guest_pc, lut), &blocks[(guest_pc & 0xFFFF) >> 2]);

	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armEmitBlockDispatch(&s_dispatch_pc, lut);

		s_block_one = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 42);
		armAsm->Ret();

		s_block_poison = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, POISON_RESULT);
		armAsm->Ret();
	});

	for (u32 i = 0; i < ENTRIES_PER_PAGE; i++)
		blocks[i].SetFnptr(reinterpret_cast<uptr>(s_block_poison));
	PC_GETBLOCK_(guest_pc, lut)->SetFnptr(reinterpret_cast<uptr>(s_block_one));

	s_dispatch_pc = guest_pc;
	EXPECT_EQ(fn(), 42);

	// A neighbouring pc must not alias onto the same block.
	s_dispatch_pc = guest_pc + 4;
	EXPECT_EQ(fn(), POISON_RESULT);
}

TEST_F(ArmExecutionTest, EnterDispatchAndExitRoundTrip)
{
	// The full entry contract the recompilers use, which the dispatch tests above
	// deliberately sidestep by having blocks RET directly.
	//
	//   EnterRecompiledCode:  prologue; jump to dispatcher
	//   <exit point>:         epilogue; ret
	//   block:                ...; jump to <exit point>
	//
	// Recompiled blocks never return -- they tail-jump to each other and finally
	// to the exit point, which is the only thing that unwinds the frame. If the
	// prologue and epilogue disagree, or if dispatch clobbers LR, the return lands
	// somewhere arbitrary instead of back here.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armBeginStackFrame(false);
		armEmitBlockDispatch(&s_dispatch_pc, s_dispatch_lut);

		s_exit_point = armGetCurrentCodePointer();
		armEndStackFrame(false);
		armAsm->Ret();

		s_block_one = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 42);
		armEmitJmp(s_exit_point);

		s_block_poison = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, POISON_RESULT);
		armEmitJmp(s_exit_point);
	});

	s_dispatch_lut[0] = reinterpret_cast<uptr>(s_block_table);
	PoisonBlockTable(s_block_table, std::size(s_block_table));
	s_block_table[0x40 >> 2] = reinterpret_cast<uptr>(s_block_one);

	s_dispatch_pc = 0x40;
	EXPECT_EQ(fn(), 42);

	// Called twice: the frame has to be reusable, not merely survivable once.
	EXPECT_EQ(fn(), 42);
}

TEST_F(ArmExecutionTest, EnterDispatchAndExitPreservesCalleeSavedRegisters)
{
	// The entry frame is what guarantees AAPCS64 across the whole recompiled
	// region, so a block clobbering callee-saved registers must not reach C++.
	//
	// The check has to happen in generated code. Returning a value in w0 would
	// prove nothing -- w0 is caller-saved, so a broken epilogue would not change
	// it. An outer frame seeds known values and protects the real caller; the
	// inner frame is the entry stub actually under test.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armBeginStackFrame(false);
		for (int i = 19; i <= 28; i++)
			armAsm->Mov(armWRegister(i), 0x100 + i);

		armBeginStackFrame(false);
		armEmitBlockDispatch(&s_dispatch_pc, s_dispatch_lut);

		s_exit_point = armGetCurrentCodePointer();
		armEndStackFrame(false);

		// Zero only if every callee-saved register survived the dispatched block.
		armAsm->Mov(RWRET, a64::wzr);
		for (int i = 19; i <= 28; i++)
		{
			armAsm->Mov(RWARG2, 0x100 + i);
			armAsm->Eor(RWARG2, armWRegister(i), RWARG2);
			armAsm->Orr(RWRET, RWRET, RWARG2);
		}

		armEndStackFrame(false);
		armAsm->Ret();

		s_block_one = armGetCurrentCodePointer();
		for (int i = 19; i <= 28; i++)
			armAsm->Mov(armXRegister(i), 0xBADBEEF);
		armEmitJmp(s_exit_point);

		s_block_poison = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, POISON_RESULT);
		armEmitJmp(s_exit_point);
	});

	s_dispatch_lut[0] = reinterpret_cast<uptr>(s_block_table);
	PoisonBlockTable(s_block_table, std::size(s_block_table));
	s_block_table[0x40 >> 2] = reinterpret_cast<uptr>(s_block_one);

	s_dispatch_pc = 0x40;
	EXPECT_EQ(fn(), 0);
}

TEST_F(ArmExecutionTest, PatchBranchRetargetsAnUnconditionalBranch)
{
	// This is what block linking does: emit a branch to a provisional target, then
	// rewrite it once the real target has been compiled.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		s_branch_site = armGetCurrentCodePointer();
		{
			a64::SingleEmissionCheckScope guard(armAsm);
			armAsm->b(1); // initially falls into path A, one instruction ahead
		}

		armAsm->Mov(RWRET, 1);
		armAsm->Ret();

		s_path_b = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 2);
		armAsm->Ret();
	});

	ASSERT_EQ(fn(), 1);

	ASSERT_TRUE(armPatchBranch(s_branch_site, s_path_b));
	EXPECT_EQ(fn(), 2);
}

TEST_F(ArmExecutionTest, PatchBranchRetargetsAConditionalBranch)
{
	// B.cond keeps its condition in the low bits, so a patch that rebuilt the word
	// carelessly would silently invert or drop the condition.
	// Uses NE rather than EQ, and puts a distinct not-taken path immediately after
	// the branch. EQ encodes as zero, so a patch that dropped the condition bits
	// would still read as EQ and the test would pass against broken code; and if
	// the branch merely targeted the next instruction, taken and not-taken would be
	// indistinguishable.
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		armAsm->Mov(RWARG2, 0);
		armAsm->Cmp(RWARG2, 1); // 0 != 1, so NE holds

		s_branch_site = armGetCurrentCodePointer();
		{
			a64::SingleEmissionCheckScope guard(armAsm);
			// +3 instructions: over both of the not-taken path's instructions, into
			// path A. +2 would land on that path's RET.
			armAsm->b(3, a64::ne);
		}

		// Reached only if the condition was corrupted.
		armAsm->Mov(RWRET, 9);
		armAsm->Ret();

		armAsm->Mov(RWRET, 1);
		armAsm->Ret();

		s_path_b = armGetCurrentCodePointer();
		armAsm->Mov(RWRET, 2);
		armAsm->Ret();
	});

	ASSERT_EQ(fn(), 1);

	ASSERT_TRUE(armPatchBranch(s_branch_site, s_path_b));
	EXPECT_EQ(fn(), 2);
}

TEST_F(ArmExecutionTest, PatchBranchRefusesOutOfRangeTargets)
{
	const auto fn = Generate<int (*)()>(m_buffer, []() {
		s_branch_site = armGetCurrentCodePointer();
		{
			a64::SingleEmissionCheckScope guard(armAsm);
			armAsm->b(1);
		}

		armAsm->Mov(RWRET, 1);
		armAsm->Ret();
	});

	// Far outside B's +/-128MB reach. The branch must be left alone so the caller
	// can fall back to an indirect jump.
	const void* far_target = reinterpret_cast<const void*>(uintptr_t(0x0000123456789000ULL));
	EXPECT_FALSE(armPatchBranch(s_branch_site, far_target));
	EXPECT_EQ(fn(), 1);

	// A non-branch instruction is likewise refused rather than corrupted.
	u8* const not_a_branch = s_branch_site + 4;
	EXPECT_FALSE(armPatchBranch(not_a_branch, s_branch_site));
	EXPECT_EQ(fn(), 1);
}

TEST_F(ArmExecutionTest, ConstantPoolJumpTrampolineReachesItsTarget)
{
	// The trampoline is what armEmitJmp/armEmitCall fall back to when a target is
	// out of branch range, so it has to be executable in its own right.
	JitBuffer pool_buffer;
	if (!pool_buffer.Allocate())
		GTEST_SKIP() << "Host did not provide JIT memory for the pool.";

	ArmConstantPool pool;
	pool.Init(pool_buffer.Ptr(), JitBuffer::SIZE);

	// GetJumpTrampoline() writes code, and in production is only ever called from
	// inside a block, where BeginCodeWrite() has already run.
	HostSys::BeginCodeWrite();
	u8* const trampoline = pool.GetJumpTrampoline(reinterpret_cast<const void*>(&TestCallee));
	HostSys::EndCodeWrite();
	ASSERT_NE(trampoline, nullptr);

	// Call the trampoline directly -- it materialises the target and branches to
	// it, so the callee's own RET returns to us.
	const auto tramp_fn = reinterpret_cast<int (*)(int, int)>(trampoline);
	EXPECT_EQ(tramp_fn(20, 22), 42);

	pool.Destroy();
}
