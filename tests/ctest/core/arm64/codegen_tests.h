// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include "common/Pcsx2Defs.h"

#include <vector>

/// Runs `exec` against a freshly-reset code buffer and compares the instruction
/// stream it generated against `expected`, which is a space-separated list of
/// 32-bit words written in hex, e.g. "d503201f d65f03c0".
///
/// `base` is the address code generation starts at. It is 4KB-aligned, which
/// makes PC-relative sequences (notably the ADRP in armMoveAddressToReg) encode
/// deterministically as long as the target stays within the same 4KB page.
void runCodegenTest(void (*exec)(void* base), const char* description, const char* expected);

/// As above, but returns the generated instruction words instead of comparing
/// them. Use this when the encoding depends on the runtime address of the code
/// buffer -- range-boundary tests, for example, where the interesting property
/// is which code path was taken rather than the exact bytes.
std::vector<u32> runCodegenWords(void (*exec)(void* base));

#define CODEGEN_TEST(command, expected) runCodegenTest([](void* base) { command; }, #command, expected)
