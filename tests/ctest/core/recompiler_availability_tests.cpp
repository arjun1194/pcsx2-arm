// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Config.h"

#include <gtest/gtest.h>

TEST(RecompilerAvailabilityTests, MatchesBuildArchitecture)
{
	// The recompilers only exist for x86-64 right now. This is the single place the
	// rest of the core asks whether recompiled code can run, so it has to track the
	// set of backends actually compiled in.
#ifdef _M_X86
	EXPECT_TRUE(AreRecompilersAvailable());
#else
	EXPECT_FALSE(AreRecompilersAvailable());
#endif
}

TEST(RecompilerAvailabilityTests, DisableRecompilersClearsBackendOptions)
{
	Pcsx2Config::RecompilerOptions opts;

	// Every recompiler defaults to on, regardless of whether the host has one.
	ASSERT_TRUE(opts.EnableEE);
	ASSERT_TRUE(opts.EnableIOP);
	ASSERT_TRUE(opts.EnableVU0);
	ASSERT_TRUE(opts.EnableVU1);
	ASSERT_TRUE(opts.EnableFastmem);

	opts.DisableRecompilers();

	EXPECT_FALSE(opts.EnableEE);
	EXPECT_FALSE(opts.EnableIOP);
	EXPECT_FALSE(opts.EnableVU0);
	EXPECT_FALSE(opts.EnableVU1);

	// Fastmem has to go too: vtlb_ResetFastmem() is gated on it, and the fault path
	// it installs ends in vtlb_DynBackpatchLoadStore(), which only exists on x86.
	EXPECT_FALSE(opts.EnableFastmem);
}

TEST(RecompilerAvailabilityTests, DisableRecompilersKeepsInterpreterOptions)
{
	Pcsx2Config::RecompilerOptions opts;
	opts.EnableEECache = true;
	opts.PauseOnTLBMiss = true;

	opts.DisableRecompilers();

	// EE cache emulation is an interpreter feature -- vtlb only consults the cache
	// when !CHECK_EEREC -- so clamping the recompilers must not take it with them.
	EXPECT_TRUE(opts.EnableEECache);
	EXPECT_TRUE(opts.PauseOnTLBMiss);
}

TEST(RecompilerAvailabilityTests, DisableRecompilersLeavesClampModesAlone)
{
	// The FPU/VU clamping modes describe arithmetic behaviour shared with the
	// interpreters, so they are not the recompilers' to clear.
	Pcsx2Config::RecompilerOptions opts;
	const u32 ee_clamp = opts.GetEEClampMode();
	const u32 vu_clamp = opts.GetVUClampMode();

	opts.DisableRecompilers();

	EXPECT_EQ(opts.GetEEClampMode(), ee_clamp);
	EXPECT_EQ(opts.GetVUClampMode(), vu_clamp);
}

TEST(RecompilerAvailabilityTests, DisableRecompilersIsIdempotent)
{
	// LoadCoreSettings() runs on every settings change, so the clamp is applied
	// repeatedly over the lifetime of a session.
	Pcsx2Config::RecompilerOptions once;
	once.DisableRecompilers();

	Pcsx2Config::RecompilerOptions twice;
	twice.DisableRecompilers();
	twice.DisableRecompilers();

	EXPECT_TRUE(once == twice);
}
