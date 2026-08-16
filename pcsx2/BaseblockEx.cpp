// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "BaseblockEx.h"

#ifdef ARCH_ARM64
#include "arm64/AsmHelpers.h"
#endif

// Repoints the branch recorded at `link_site` so that it targets `target`.
//
// The block cache itself is architecture-neutral, but this is not. x86 records
// the address of a jmp/jcc's rel32 field and the patch is a plain store of a
// byte displacement. AArch64 records the address of the branch instruction: the
// displacement is counted in instructions, is narrower, shares its word with the
// opcode, and the instruction cache has to be flushed afterwards.
//
// Each recompiler registers link sites in whichever form its own patcher expects,
// so the two conventions never meet.
static void PatchLinkSite(uptr link_site, uptr target)
{
#ifdef ARCH_ARM64
	armPatchBranch(reinterpret_cast<void*>(link_site), reinterpret_cast<const void*>(target));
#else
	// Relative to the end of the displacement field.
	*(s32*)link_site = static_cast<s32>(target - (link_site + 4));
#endif
}

BASEBLOCKEX* BaseBlocks::New(u32 startpc, uptr fnptr)
{
	std::pair<linkiter_t, linkiter_t> range = links.equal_range(startpc);
	for (linkiter_t i = range.first; i != range.second; ++i)
		PatchLinkSite(i->second, fnptr);

	return blocks.insert(startpc, fnptr);
}

int BaseBlocks::LastIndex(u32 startpc) const
{
	if (0 == blocks.size())
		return -1;

	int imin = 0, imax = blocks.size() - 1;

	while (imin != imax)
	{
		const int imid = (imin + imax + 1) >> 1;

		if (blocks[imid].startpc > startpc)
			imax = imid - 1;
		else
			imin = imid;
	}

	return imin;
}

#if 0
BASEBLOCKEX* BaseBlocks::GetByX86(uptr ip)
{
	if (0 == blocks.size())
		return 0;

	int imin = 0, imax = blocks.size() - 1;

	while(imin != imax) {
		const int imid = (imin+imax+1)>>1;

		if (blocks[imid].fnptr > ip)
			imax = imid - 1;
		else
			imin = imid;
	}

	if (ip < blocks[imin].fnptr ||
		ip >= blocks[imin].fnptr + blocks[imin].x86size)
		return 0;

	return &blocks[imin];
}
#endif

void BaseBlocks::Link(u32 pc, s32* jumpptr)
{
	BASEBLOCKEX* targetblock = Get(pc);
	const uptr target = (targetblock && targetblock->startpc == pc) ? targetblock->fnptr : recompiler;

	PatchLinkSite((uptr)jumpptr, target);
	links.insert(std::pair<u32, uptr>(pc, (uptr)jumpptr));
}
