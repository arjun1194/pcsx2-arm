// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "codegen_tests.h"

#include "arm64/AsmHelpers.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <cstring>

namespace a64 = vixl::aarch64;

// Aligned to 4KB so that ADRP-relative sequences encode deterministically:
// ADRP works in architectural 4KB pages regardless of the host page size, so
// anchoring the buffer to a page boundary keeps the page displacement at zero
// for any target inside the buffer.
alignas(4096) static u8 s_code_buffer[16 * 1024];

// Emits into s_code_buffer and returns the number of bytes generated.
//
// This deliberately does not go through armStartBlock()/armEndBlock(): those
// call into the JIT memory allocator and flush the instruction cache, neither
// of which an encoding test needs. Staying out of them is what lets this suite
// run identically on every ARM64 host, including ones where JIT memory is
// unavailable entirely.
static size_t emitToBuffer(void (*exec)(void* base))
{
	std::memset(s_code_buffer, 0, sizeof(s_code_buffer));

	a64::MacroAssembler masm(static_cast<vixl::byte*>(s_code_buffer), sizeof(s_code_buffer));

	// Mirror the reservations armStartBlock() makes, so that macros which need a
	// scratch register pick the same one they would in a real recompiled block.
	masm.GetScratchVRegisterList()->Remove(31);
	masm.GetScratchRegisterList()->Remove(RSCRATCHADDR.GetCode());

	armAsm = &masm;
	armAsmPtr = s_code_buffer;
	armAsmCapacity = sizeof(s_code_buffer);
	armConstantPool = nullptr;

	exec(s_code_buffer);

	masm.FinalizeCode();
	const size_t size = masm.GetSizeOfCodeGenerated();

	armAsm = nullptr;
	armAsmPtr = nullptr;
	armAsmCapacity = 0;
	armConstantPool = nullptr;

	return size;
}

std::vector<u32> runCodegenWords(void (*exec)(void* base))
{
	const size_t size = emitToBuffer(exec);

	std::vector<u32> words(size / sizeof(u32));
	std::memcpy(words.data(), s_code_buffer, words.size() * sizeof(u32));
	return words;
}

void runCodegenTest(void (*exec)(void* base), const char* description, const char* expected)
{
	if (!expected)
		return;

	const size_t size = emitToBuffer(exec);

	char str[4096] = {};
	char* strPtr = str;
	for (size_t i = 0; (i + sizeof(u32)) <= size; i += sizeof(u32))
	{
		u32 insn;
		std::memcpy(&insn, s_code_buffer + i, sizeof(insn));

		const size_t remaining = sizeof(str) - static_cast<size_t>(strPtr - str);
		const int written = std::snprintf(strPtr, remaining, "%08x ", insn);
		if (written <= 0 || static_cast<size_t>(written) >= remaining)
			break;

		strPtr += written;
	}
	if (strPtr != str)
	{
		// Remove final space
		*--strPtr = '\0';
	}

	EXPECT_STRCASEEQ(expected, str) << "Unexpected codegen from " << description;
}
