// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Config.h"

#include <gtest/gtest.h>

TEST(RecompilerAvailabilityTests, MatchesBuildArchitecture)
{
	// These are the single place the rest of the core asks which recompilers can
	// run, so they have to track the backends actually compiled in.
	//
	// The IOP recompiler exists on both architectures; the EE and VU ones are
	// still x86-only.
	EXPECT_TRUE(IsIOPRecompilerAvailable());
#ifdef _M_X86
	EXPECT_TRUE(IsEERecompilerAvailable());
	EXPECT_TRUE(IsVURecompilerAvailable());
#else
	EXPECT_FALSE(IsEERecompilerAvailable());
	EXPECT_FALSE(IsVURecompilerAvailable());
#endif
}

TEST(RecompilerAvailabilityTests, DisableUnavailableClearsOnlyMissingBackends)
{
	Pcsx2Config::RecompilerOptions opts;

	// Every recompiler defaults to on, regardless of whether the host has one.
	ASSERT_TRUE(opts.EnableEE);
	ASSERT_TRUE(opts.EnableIOP);
	ASSERT_TRUE(opts.EnableVU0);
	ASSERT_TRUE(opts.EnableVU1);
	ASSERT_TRUE(opts.EnableFastmem);

	opts.DisableUnavailableRecompilers();

	// Each option must survive exactly when its backend exists -- clamping one
	// recompiler must not take an unrelated one with it.
	EXPECT_EQ(opts.EnableEE, IsEERecompilerAvailable());
	EXPECT_EQ(opts.EnableIOP, IsIOPRecompilerAvailable());
	EXPECT_EQ(opts.EnableVU0, IsVURecompilerAvailable());
	EXPECT_EQ(opts.EnableVU1, IsVURecompilerAvailable());

	// Fastmem is tied to the EE recompiler: vtlb_ResetFastmem() is gated on it,
	// and the fault path it installs ends in vtlb_DynBackpatchLoadStore(), which
	// only exists on x86.
	EXPECT_EQ(opts.EnableFastmem, IsEERecompilerAvailable());
}

TEST(RecompilerAvailabilityTests, DisableUnavailableKeepsInterpreterOptions)
{
	Pcsx2Config::RecompilerOptions opts;
	opts.EnableEECache = true;
	opts.PauseOnTLBMiss = true;

	opts.DisableUnavailableRecompilers();

	// EE cache emulation is an interpreter feature -- vtlb only consults the cache
	// when !CHECK_EEREC -- so clamping the recompilers must not take it with them.
	EXPECT_TRUE(opts.EnableEECache);
	EXPECT_TRUE(opts.PauseOnTLBMiss);
}

TEST(RecompilerAvailabilityTests, DisableUnavailableLeavesClampModesAlone)
{
	// The FPU/VU clamping modes describe arithmetic behaviour shared with the
	// interpreters, so they are not the recompilers' to clear.
	Pcsx2Config::RecompilerOptions opts;
	const u32 ee_clamp = opts.GetEEClampMode();
	const u32 vu_clamp = opts.GetVUClampMode();

	opts.DisableUnavailableRecompilers();

	EXPECT_EQ(opts.GetEEClampMode(), ee_clamp);
	EXPECT_EQ(opts.GetVUClampMode(), vu_clamp);
}

TEST(RecompilerAvailabilityTests, DisableUnavailableIsIdempotent)
{
	// LoadCoreSettings() runs on every settings change, so the clamp is applied
	// repeatedly over the lifetime of a session.
	Pcsx2Config::RecompilerOptions once;
	once.DisableUnavailableRecompilers();

	Pcsx2Config::RecompilerOptions twice;
	twice.DisableUnavailableRecompilers();
	twice.DisableUnavailableRecompilers();

	EXPECT_TRUE(once == twice);
}
