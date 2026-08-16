// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "arm64/AsmHelpers.h"

#include "common/HostSys.h"
#include "common/Pcsx2Defs.h"

#include <memory>

namespace ArmJitTest
{
	// A slab of executable memory, mapped the same way SysMemory maps the
	// recompiler code region so that tests exercise the real mechanism.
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

	// Generates a block with `emit` and returns it as a callable. The cursor is
	// reset each time, so each call replaces the previous block.
	template <typename Fn>
	Fn Generate(JitBuffer& buffer, void (*emit)())
	{
		armSetAsmPtr(buffer.Ptr(), JitBuffer::SIZE, nullptr);
		u8* const code = armStartBlock();
		emit();
		armEndBlock();
		return reinterpret_cast<Fn>(code);
	}
} // namespace ArmJitTest
