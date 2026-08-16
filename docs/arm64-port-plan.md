# ARM64 Recompiler Port — Staging Plan

**Status:** in progress. Steps 1, 2a and 2c are landed, and step 3 has a working first cut that
boots the BIOS. Step 2b is blocked; the rest is planned work.

This document exists because the dependency order in the original port plan does not hold up
against the code. It records what the mismatch is, the evidence for it, and the corrected
sequence being followed instead. It is a working document — update it when the plan changes.

**Framing:** this is an **ARM64** port, not an Apple Silicon one. The same backend serves
Android, Windows on ARM, iOS/iPadOS, and ARM64 Linux. Apple Silicon is the reference host used
for development, nothing more. Keep platform-specific assumptions out of `pcsx2/arm64/` and
behind the abstractions described in "Platform boundary" below.

---

## 1. The problem with the original ordering

The original plan sequenced the work as:

> 3. **vtlb / fastmem + backpatching** — implement `vtlb_DynBackpatchLoadStore`. Both CPU
>    recompilers need working loads and stores, so this gates everything downstream.
> 4. **IOP recompiler (`iR3000A`)** — smallest, self-contained CPU.
> 5. **EE recompiler (`iR5900`)** — the main event.

Three things are wrong with putting fastmem backpatching at step 3.

### 1.1 The IOP recompiler does not use vtlb code generation

The claim that "both CPU recompilers need working loads and stores" from vtlb is not true of the
IOP. `iR3000Atables.cpp` implements its memory accesses as ordinary calls:

```cpp
xFastCall((void*)iopMemRead32);
```

There are no references to `vtlb_DynGenRead`/`vtlb_DynGenWrite` anywhere in `iR3000A.cpp` or
`iR3000Atables.cpp`. The IOP recompiler therefore does not depend on step 3 at all, and can be
built immediately after the shared code generation infrastructure.

### 1.2 Fastmem is EE-only, so nothing can reach the backpatcher

`CHECK_FASTMEM` is defined as `EnableEE && EnableFastmem`. Fastmem is an EE feature. Until an
ARM64 EE recompiler exists and emits fastmem accesses, `vtlb_DynBackpatchLoadStore` has no
reachable caller — its only call site is the fault handler `vtlb_BackpatchLoadStore` in
`pcsx2/vtlb.cpp`, which is reached only from a fault against a fastmem mapping.

### 1.3 The backpatcher's contract is defined by the emitter it patches

This is the decisive point. Backpatching rewrites the faulting load/store *in place*:

- `code_size` is the number of bytes to overwrite at the faulting site.
- `gpr_bitmask` / `fpr_bitmask` describe which registers are live, which comes from the
  recompiler's register allocator.
- `address_register` / `data_register` are allocator-assigned register numbers.

All of that is dictated by how the EE recompiler emits the access. Writing the ARM64 backpatcher
before the ARM64 EE emitter exists means inventing a contract and then rewriting it once the
emitter lands. That is the most expensive kind of speculative work: intricate, unreviewable
(no caller to read it against), and untestable end to end.

### 1.4 What step 3 asked for that *is* already done

The plan also asked for an audit of 4KB host-page-size assumptions in vtlb/fastmem. That work
already exists upstream: `vtlb_MismatchedHostPageSize()`, `vtlb_IsHostAligned()`,
`vtlb_HostPage()`, `vtlb_HostAlignOffset()` and `vtlb_IsHostCoalesced()` in `pcsx2/vtlb.cpp`
handle a host page larger than the guest page, coalescing the four 4KB guest pages that share a
16KB host page.

Worth flagging for later: that path has most likely **never executed**, because the only
platform with fastmem today is x86, where host and guest page sizes both being 4KB makes
`vtlb_MismatchedHostPageSize()` false. It is written but unexercised, and Apple Silicon /
newer Android will be the first hosts to run it. Treat it as unproven code, and cover it when
fastmem is enabled in step 6.

---

## 2. Corrected dependency graph

What actually depends on what:

```
codegen infrastructure  (register allocation, block cache, dispatcher, thunks)
        |
        +--> IOP recompiler          (memory via direct iopMemRead/Write calls)
        |
        +--> vtlb slow-path emitters
                    |
                    +--> EE recompiler core   (loads/stores via the slow path)
                                |
                                +--> fastmem + backpatching   <-- contract defined here
                                |
                                +--> EE MMI / EE FPU
                                |
                                +--> microVU (VU0/VU1)
```

The single change that matters: **fastmem backpatching moves from before the CPUs to after the
EE core**, because the EE core is what defines its contract.

---

## 3. Revised staging

Each step lands as its own PR with tests green. Steps are smaller than the original plan's,
because a 15,000-line PR does not get reviewed.

| # | Step | Status | Depends on |
|---|---|---|---|
| 1 | ARM64 codegen test harness | **done** | — |
| 2a | Platform capability gate (per-CPU `Is*RecompilerAvailable`) | **done** | — |
| 2b | Non-fatal JIT memory allocation | **blocked** — see §4.1 | 2a, SW renderer + VIF fallbacks |
| 2c | Shared codegen infrastructure: block cache, branch patching, dispatch, entry/exit | **done** | 1 |
| 3 | IOP recompiler (`iR3000A`) — first end-to-end proof that recompiled code runs | **in progress** — boots the BIOS; 41 of ~60 opcodes native, see §3.1 | 2c |
| 4 | vtlb slow-path emitters (`vtlb_DynGenRead`/`Write`, dispatchers) | planned | 2c |
| 5 | EE recompiler core: branches, load/store, mult/div | planned | 4 |
| 6 | Fastmem + `vtlb_DynBackpatchLoadStore` | planned | 5 |
| 7 | EE MMI (SSE → NEON) | planned | 5 |
| 8 | EE FPU / FPUd (non-IEEE behaviour) | planned | 5 |
| 9 | microVU (VU0/VU1) | planned | 5, 7, 8 |
| 10 | Savestate compatibility — replace the `vuJITFreeze` hack | planned | 9 |
| 11 | Reword the `CMakeLists.txt` ARM64 warning | planned | 3–9 |

Step 11 is deliberately last. The warning is load-bearing user communication, not decoration.

### 3.1 IOP opcode coverage

Everything not listed as native still runs correctly — it falls through to the interpreter's
handler. This table is the fine-grained progress tracker for step 3.

| Group | Native | Still interpreted |
|---|---|---|
| Shifts | SLL, SRL, SRA, SLLV, SRLV, SRAV | — |
| Arithmetic (reg) | ADDU, SUBU | ADD, SUB *(trap on overflow)* |
| Logic (reg) | AND, OR, XOR, NOR | — |
| Compare (reg) | SLT, SLTU | — |
| Arithmetic (imm) | ADDIU | ADDI *(traps)* |
| Logic (imm) | ANDI, ORI, XORI | — |
| Compare (imm) | SLTI, SLTIU | — |
| Upper immediate | LUI | — |
| Loads | LB, LBU, LH, LHU, LW, LWL, LWR | — |
| Stores | SB, SH, SW, SWL, SWR | — |
| Mul/div | MULT, MULTU, DIV, DIVU | — |
| HI/LO moves | MFHI, MFLO, MTHI, MTLO | — |
| Branches and jumps | — | all *(need delay-slot handling)* |
| Coprocessor | — | all |

Compiled blocks keep `&psxRegs` in x19 for their whole lifetime. GPR sits at offset 0 and
pc/cycle a few hundred bytes in, so one callee-saved register reaches everything, and it
survives the calls generated code makes into the handlers.

Bookkeeping is deferred across runs of pure-register instructions: those cannot observe pc or
the cycle counter, so both are settled at the first instruction that could —
`iopRecOpIsPureRegister()` decides, and `PureRegisterOpsAreNativelyImplemented` sweeps the
encoding space to confirm every opcode it accepts really is native. Being wrong conservatively
costs a redundant flush; being wrong the other way would let a handler read a stale pc.

Two rules govern what may be claimed natively, and both are asserted by
`TrappingAndMemoryOpsAreNotClaimed`:

- **Nothing that traps.** ADD/ADDI/SUB raise on signed overflow. A native version that ignored
  that would be wrong in a way no boot test would reveal.
- **Nothing that redirects control flow.** Compiled code writes `pc` before each instruction, so
  a flow-changing instruction has to end the block (`IsBlockEnd()`), and a native implementation
  would additionally have to run the delay slot itself the way `doBranch()` does.

Every native opcode is covered by a differential test against the interpreter — see §5.

### 3.2 Measured performance — the recompiler is not yet faster

Measured on the reference host (Apple M5), booting a BIOS with `EnableIOP` toggled:

| Metric | Recompiler | Interpreter | Ratio |
|---|---|---|---|
| Time to `DS2 Config Finished` | 1.780 s | 1.737 s | 1.02x *slower* |
| IOP cycles per second of IOP execution time | 166.3M | 166.4M | **0.999x** |
| Same, with block invalidation disabled | 175.3M | 169.8M | 1.032x |

So 41 native opcodes have bought approximately nothing so far. Three things this establishes:

1. **A whole-system benchmark cannot see the IOP recompiler at all.** The IOP is clock-locked to
   the EE through `psxRegs.iopCycleEE`, so it only runs as many cycles as the interpreted EE
   asks for. Both configurations reach the same ~700M IOP cycles in the same wall time. Any IOP
   measurement has to time `psxCpu->ExecuteBlock()` itself.

2. **Block invalidation cost about 3%, and was also wrong.** `iopMemWrite32()` calls
   `psxCpu->Clear()` on *every* IOP RAM write, and `recClearIOP()` invalidated a fixed
   `MAX_BLOCK_BYTES` window unconditionally. Worse, it never masked the address to physical:
   the DMA paths invalidate using *hardware register* addresses (CDVD passes `HW_DMA3_MADR`
   with a sector's worth of instructions), and because unmapped pages resolve through the same
   `recRAM` base, `0x1F801080` aliased onto RAM offset `0x1080` — so every sector read nulled
   live code. Fixed: mask to physical, ignore ranges that cannot hold code, clamp the backscan
   to the containing 64KB page, and skip entries that are already clear.

3. **The per-block round trip into C++ is the real suspect.** Blocks end at branches, IOP code
   branches every few instructions, and every block return goes through the C++ loop in
   `recExecuteBlock()` for cycle accounting. Even with invalidation removed entirely the
   recompiler only reaches 1.03x, which is far short of what removing the fetch, decode and
   dispatch from ~41 opcodes should give.

**Do not claim a speedup for this recompiler until these numbers move.** The scaffolding is
correct and the opcodes are verified against the interpreter, but correctness is all that has
been demonstrated so far.

### 3.3 The IOP is ~10% of wall time, which caps everything above

Timing `psxCpu->ExecuteBlock()` against total emulation time, same BIOS boot, with the clock
instrumentation's own cost calibrated out (it was *half* the raw figure — 91M calls at ~12 ns per
`steady_clock::now()`):

| | IOP time | Total | IOP share |
|---|---|---|---|
| Recompiler | 2.18 s | 21.1 s | **10.3%** |
| Interpreter | 2.32 s | 22.0 s | **10.5%** |

Two consequences, and they set the direction of the whole port:

1. **An infinitely fast IOP would buy about 10%.** Every remaining IOP optimisation — native
   branches, a generated dispatcher, cheaper invalidation — competes for a slice of that 10%.
   The other ~90% is the interpreted EE. Step 4 and step 5 are where the performance is.

2. **The IOP runs in tiny slices.** `ExecuteBlock()` is called 91 million times in 21 seconds,
   about 24 ns of IOP work per call. Per-call and per-block overheads therefore dominate, which
   is why block-level work shows up so weakly, and why moving the loop into generated code helps
   far less here than it does on x86 where the EE recompiler drives much longer slices.

**Gate for further IOP work:** it is worth doing only when it is cheap and verifiable, or once
an EE recompiler exists and changes the ratio. Anything expensive on the IOP should wait behind
steps 4 and 5.

One correctness note recorded from the design review before it is forgotten: moving the
execution loop into generated code is **not** semantics-preserving here. Cycle accounting and
the `HW_ICFG` BIOS-vector check currently run once per *chain* of blocks, not per block, because
blocks that end at the instruction cap or a page boundary do not end the chain. Per-block
accounting would change the guest pc at timeslice exit. x86 does not have this problem because
every x86 block ends in a branch test, so per-block accounting is already its semantic.

**The 64-bit cycle counter must be updated 64 bits wide.** `psxRegs.cycle` is a `u64`. An
earlier version of the recompiler incremented it with a 32-bit load/add/store, so only the low
word advanced. At the IOP's clock that wraps in roughly two minutes, after which the counter
runs backwards and the EE/IOP cycle accounting goes haywire. Boot tests are far too short to
reach it.

**Compare all 34 registers, not 32.** HI and LO sit at indices 32 and 33 of the same array. A
comparison that stops at 32 makes every MULT and DIV test vacuous, and it hid a real bug:
`RWRET` and `RWARG1` are both `w0`, so materialising -1 into `RWRET` on DIV's divide-by-zero
path overwrote `rs` before it was stored to HI.

---

## 4. Platform boundary

Most of what the original plan listed as "platform abstraction to be written" already exists in
`common/HostSys.h` and should be used rather than duplicated:

| Concern | Existing facility |
|---|---|
| Memory protection | `HostSys::MemProtect` |
| W^X toggling | `HostSys::BeginCodeWrite` / `EndCodeWrite` (Apple ARM64: `pthread_jit_write_protect_np`) |
| I-cache invalidation | `HostSys::FlushInstructionCache` (no-op on x86, real on ARM64) |
| Host page size | `HostSys::GetRuntimePageSize`, plus the `__pagesize` / `__pageshift` constants |
| Fault handling | `PageFaultHandler::Install` |
| JIT-capable mappings | `SharedMemoryMappingArea::Create(size, jit)` — uses `MAP_JIT` on Apple |

What was genuinely missing is the **capability query**, added in step 2a and now split per
CPU in `pcsx2/Config.h`: `IsEERecompilerAvailable()`, `IsIOPRecompilerAvailable()` and
`IsVURecompilerAvailable()`. A single flag stopped working as soon as one architecture had
some backends and not others.

### 4.1 Why "run without JIT memory" is not a small change

Step 2b was attempted and reverted. The intent was to let a host that refuses JIT memory fall
back to the interpreters instead of failing to launch, by making the code-region mapping
non-fatal and feeding the result into the availability queries.

That is not sufficient, because **the EE/VU/IOP recompilers are not the only users of the code
region**:

- `GS/Renderers/Common/GSFunctionMap.cpp` takes `SysMemory::GetSWRec()` for the software
  renderer's runtime code generator. That file is in `Renderers/Common`, not `x86`, and the
  ARM64 software rasterizer (`GSDrawScanlineCodeGenerator.arm64.cpp`) is already working.
- The VIF unpack recompiler takes `SysMemory::GetVIFUnpackRec()`, and `pcsx2/arm64/Vif_Dynarec.cpp`
  is likewise already working on ARM64.

So dropping the code region breaks two subsystems that function on ARM64 *today*, independently
of the CPU recompilers. This was confirmed empirically: forcing the JIT reservation to fail made
startup stop immediately after the fallback warning rather than continuing to the interpreters.

Making PCSX2 genuinely runnable without executable memory therefore requires non-JIT paths for
the software renderer and the VIF unpack, which is a much larger piece of work than the CPU
recompiler gate. It is worth doing for iOS, but it is its own project and should not be smuggled
into the recompiler port. Until then, JIT memory stays a hard requirement and allocation failure
stays fatal.

Note also that data and code are reserved as a *single* `MAP_JIT` region
(`MainSize + CodeSize`), so on a JIT-forbidden host the entire reservation fails — there is no
partial-success state to recover from without restructuring the reservation itself.

### 4.2 Block cache vs. block linking

`BaseblockEx` is **not** x86 code — it is the block cache: metadata, a sorted lookup, the
recompiler LUT helpers (`recLUT_SetPage`, `PC_GETBLOCK_`) and link bookkeeping. Its only x86
references are naming: `x86size`, `GetByX86`. It has been moved to `pcsx2/` and now builds on
every architecture; it never needed an ARM64 twin.

The **linking**, however, is architecture-specific. `BaseBlocks::Link()` patches a branch with

```cpp
*jumpptr = (s32)(targetblock->fnptr - (sptr)(jumpptr + 1));
```

which is an x86 `jmp rel32`. On ARM64 the displacement is counted in instructions, is 26 bits
wide, shares its word with the opcode, and needs an explicit instruction-cache flush afterwards.
`armPatchBranch()` in `pcsx2/arm64/AsmHelpers.cpp` provides that, and `BaseBlocks` now routes
both of its patch sites through an architecture-neutral `PatchLinkSite()`.

Note the two architectures record link sites in different forms: x86 stores the address of the
displacement field, ARM64 the address of the branch instruction. Each recompiler registers what
its own patcher expects, so the conventions never meet — but a recompiler that registers the
wrong one will corrupt code rather than fail loudly.

### Note on probing for JIT support

Do **not** probe JIT availability by generating a function and calling it. On the platforms that
matter here — iOS without the `dynamic-codesigning` entitlement, hardened Linux — the failure
mode is a signal that cannot be caught portably, so the probe crashes instead of returning
false. The observable signal is `MAP_JIT` failing at *allocation* time, which is what step 2b
uses.

---

## 5. Testing

Three tiers, as originally planned, with one addition learned from steps 1–2a.

1. **Encoding tests** — assemble via PCSX2's own ARM64 helpers, assert on the emitted
   instruction words. See `tests/ctest/core/arm64/`. Host-OS independent: the harness drives
   `MacroAssembler` directly rather than going through `armStartBlock()`/`armEndBlock()`, so it
   does not need JIT memory and runs anywhere.
2. **Execution tests** — generate into real JIT memory via `armStartBlock()`/`armEndBlock()` and
   call the result. See `tests/ctest/core/arm64/execution_tests.cpp`. This is what covers W^X
   toggling, cache maintenance, and prologue/epilogue balance; an encoding test cannot reach any
   of it, and on ARM64 the instruction cache is not coherent, so correct bytes in memory and
   correct instructions executing are separate claims. Confirmed working on an ad-hoc signed
   test binary — `MAP_JIT` does not need an explicit entitlement for this.
3. **Differential testing against the interpreter** — the highest-value technique available.
   PCSX2 ships working interpreters for all three CPUs; run identical guest code through both
   and compare register/memory state. Build this during step 2c so every later step benefits.
4. **BIOS boot** — the cheapest end-to-end check, and the first one that exercises both guest
   CPUs for real. Put a BIOS image in the PCSX2 `bios/` data directory, set `BIOS` under
   `[Filenames]` in `PCSX2.ini`, and launch with `-bios`. A healthy run reaches
   `UpdateVSyncRate: Mode Changed to DVD NTSC` and `Pad: DS2 Config Finished`; the latter is
   IOP-side driver work, so it does not appear unless the IOP is genuinely executing.

   This is what to run after every recompiler change before trusting it. Keep BIOS images out
   of the repository — they are copyrighted, and `/ps2-bios-all-bios/` is gitignored for local
   use.

   Baseline on the reference host (Apple M5, interpreters only, 2026-08-16): boots cleanly, VM
   subsystems initialised in ~630 ms, no errors beyond a missing `patches.zip` resource.

5. **Game compatibility runs** — the real bar, and mostly manual. `pcsx2-gsrunner` supports
   automated GS regression runs.

**Verify expected encodings against an independent assembler.** Deriving them by hand is
error-prone; during step 1 a hand-derived CBNZ maximum-range value (`35ffffe0`) turned out to
decode as a *backward* branch of −4, and the correct value was `357fffe0`. Round-tripping
through `clang -c` plus `llvm-objdump` catches this immediately.

**Untested infrastructure rots.** Step 1 added the first tests to touch
`pcsx2/arm64/AsmHelpers.cpp` and immediately found two real defects in `ArmConstantPool` (see
below). Assume anything in the ARM64 tree without a test is wrong until covered.

---

## 6. Defects found so far

Recorded because each one argues for covering ARM64 infrastructure before building on it.

| Where | Defect | Fixed in |
|---|---|---|
| `ArmConstantPool::GetLiteral` | Deduplication never worked — the lookup map was read but never inserted into, so every request allocated a fresh slot | step 1 |
| `ArmConstantPool::GetLiteral` | Capacity check tested for 8 free bytes but wrote 16, at an offset aligned *up* past `m_used` — a buffer overrun on a near-full pool | step 1 |
| `CHECK_EEREC` on ARM64 | Reported the EE recompiler as enabled while the interpreter ran, which skipped EE cache emulation in vtlb and left fastmem mappings installed against an unimplemented backpatch handler | step 2a |
| `VMManager::LogCPUCapabilities` | The ARM64 NEON check sat inside an `ARCH_X86` block, so ARM64 builds logged no CPU extensions at all | step 2a |

Two known issues left deliberately unfixed:

- `armMoveAddressToReg` in `pcsx2/arm64/AsmHelpers.cpp` has an unreachable branch: `page_offset`
  is masked to `0xFFF` and `Assembler::IsImmAddSub` is `IsUint12(imm) || …`, so the preceding
  ADRP+ADD branch always wins and the `IsImmLogical` path is dead. Harmless; removing it changes
  no behaviour and only adds review surface.
- `Pcsx2Config::CpuOptions::ApplySanityCheck()` is never called from anywhere in the tree.

---

## 7. Build notes

The reference host is Apple Silicon. See the upstream build instructions for the general
process; the notes here are the ones that cost time.

- `enable_testing()` is scoped to `tests/ctest`, so `ctest` run from `build/` reports
  "No tests were found". Run it from `build/tests/ctest`, or use `make unittests`.
- macOS ships an ancient BSD `patch` that reverse-applies the Qt patch and exits 0. Shim GNU
  `patch` (`brew install gpatch`) onto `PATH` before running the dependency script.
- Xcode no longer bundles the Metal shader compiler by default:
  `xcodebuild -downloadComponent MetalToolchain`.
- The build leaves bundled dylibs unsigned. Sign nested libraries first, then the bundle with
  `pcsx2/Resources/PCSX2.entitlements` (which carries `allow-jit`).
