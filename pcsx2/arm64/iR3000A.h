// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0

#pragma once

#include "arm64/AsmHelpers.h"

#include "common/Pcsx2Defs.h"

/// Emits a native ARM64 implementation of `code` into the block currently being
/// assembled, and returns true. Returns false without emitting anything when the
/// opcode has no native implementation yet, in which case the caller falls back
/// to calling the interpreter's handler.
///
/// Only instructions that cannot fault, trap, or redirect control flow are
/// handled here -- ADD/ADDI/SUB are excluded because they trap on overflow, and
/// loads and stores because they go through the IOP memory handlers.
///
/// `regs` must hold the address of psxRegs, and must be callee-saved: the
/// generated code keeps it live across calls into the memory handlers. Compiled
/// blocks set it up once in their prologue, which is what lets the GPRs, pc and
/// cycle counter all be reached by immediate offset instead of being
/// re-materialised for every access.
///
/// Exposed for the differential tests, which drive it directly rather than
/// through a compiled block.
bool iopRecEmitNativeOp(u32 code, const vixl::aarch64::Register& regs);

/// True for instructions that are implemented natively and touch nothing but the
/// register file. Compiled blocks use this to defer the pc and cycle bookkeeping
/// across runs of them, settling it at the first instruction that could observe
/// either. Anything not covered natively must report false, or a handler would
/// read a stale pc.
bool iopRecOpIsPureRegister(u32 code);

/// Test hooks for the block-invalidation tests. `pc` is a guest address; these
/// go through the same LUT lookup compiled code uses, so a test can plant a
/// marker and check whether recClearIOP() removed it.
void iopRecTestSetBlock(u32 pc, uptr fnptr);
uptr iopRecTestGetBlock(u32 pc);
