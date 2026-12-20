# JIT plan for the STJR 8086 emulator

Goal: minimize host CPU utilization by replacing the per-instruction
interpreter (`Stjr86Cpu::step()`) with an x86-64 JIT for the hot code paths,
while keeping the interpreter as the reference implementation and fallback.

## Current state

- `step()` does full prefix decoding plus a big `execOpcode()` switch per
  instruction. Memory access goes through `readMem8/16` / `writeMem*`
  (20-bit mask + `emsXlat()`), port I/O through `portHook`, interrupts through
  `doInterrupt()` -> `interruptHook` or IVT fetch.
- The frame loop (`stjr86emu.cpp`) runs the CPU in 2048-instruction slices
  (`runSlice`), injecting IRQ0 between slices, with a park heuristic based on
  the IP window plus `g_memWrites` / `g_portReads` counters, an F000 ROM-stub
  intercept before every `step()`, and a per-instruction `vga.setHostMs()`.
- Boot runs ~130k instr/frame (cap 300k). The interpreter is the bottleneck
  in CPU-bound phases (main loop, movie decoder).
- Guest state is a flat struct (`r`, `e`, `ip`, `flags`, `_mem` 32 MB);
  `stepHook` is never set in the live path. The interpreter is DOSBox-exact
  on flag quirks, so it stays as reference/fallback and the JIT covers only
  the hot, simple subset.

## Design

- **Target:** hand-rolled x86-64 code generator (no LLVM dependency).
  Interpreter fallback on non-x86-64. New files `stjr86jit.cpp` / `stjr86jit.h`
  plus a `module.mk` entry; `Stjr86Cpu` gains a `jitRun(maxInstr)` entry point
  and a `jitEnabled` flag.
- **Code cache:** hash table keyed by guest linear PC (`(CS<<4) | IP`) ->
  translated basic block, capped at ~8-16 MB, flush-on-full. Blocks end at
  control-flow boundaries and at any untranslated opcode. Exits go through a
  runtime trampoline that saves state, then links to the next block or
  returns to the driver.
- **State mapping:** guest GP regs live in host registers during a block,
  spilled to the `CpuState` struct at exits. 8086 flag semantics differ from
  x86-64 (PF is low-byte parity; INC/DEC preserve CF; GRP2 shift/rotate
  quirks; SHR OF quirk), so translate ALU ops natively only where flag
  computation is straightforward; route quirk-laden ops (shifts/rotates,
  MUL/DIV, `66`-prefix 32-bit ops) to C++ helpers or a one-instruction
  interpreter fallback.
- **Memory:** direct loads/stores against `_mem`, `and addr, 0xFFFFF` for the
  20-bit wrap, and a `cmp addr, 0xA0000; jae slowpath` guard for the EMS
  window (slow path uses the existing `emsXlat` logic).
- **Interrupts / slices / park heuristic:** blocks check an instruction
  budget and an IRQ-pending flag at block exits only (IRQ0 delivery is
  already slice-granular). `jitRun` returns the same `ipMin` / `ipMax` and
  maintains `g_memWrites`, `g_portReads`, and `cycles`, so the park heuristic
  and HLT wake logic work unchanged. `CS == 0xF000` is never translated --
  blocks exit to the existing ROM-stub intercept. `setHostMs` becomes a
  per-block update.
- **Self-modifying code & EMS remapping:** a 256-entry "code page" bitmap;
  `writeMem*` checks it and flushes cached blocks for the written page.
  Any EMS page map/unmap (INT 67h) flushes the whole cache.
- **REP string ops:** call a C++ helper (the interpreter already has the
  loop semantics). Native `REP MOVSB` only if profiling demands it.

## Phases (each gated on build + boot smoke test at 60 fps)

1. **Baseline measurement** -- DONE (perf record, 12 s of boot, 40k samples).
   ~73% of sampled cycles are the guest-execution path: `execOpcode` 19%,
   `runSlice` 9%, `step()` 8%, `fetch8` 7%, `readMem8`/`segOff`/`emsXlat`
   ~15% combined, plus `setFlag`, `decodeModRM`, register helpers. The
   interpreter runs at only ~4 MIPS (~700 host cycles per guest instruction)
   because every byte fetch goes through 3-4 non-inlined function calls and
   `std::function` checks. Audio resampling is ~3.5%, frame body ~5%. A JIT
   is the right lever.
2. **Infrastructure** -- DONE. Code cache (8 MB mmap, hash by linear PC),
   emitter, entry stub, `jitBlockExit`/`jitStepOne`/`jitXlat` helpers,
   translator for the safe core: `MOV`, ALU r/m/reg + immediate, `TEST`,
   `XCHG`, `LEA`, `PUSH`/`POP` (incl. FF/6, FF/7, 8F), `INC`/`DEC`, `Jcc`,
   `JMP`/`CALL`/`RET`, `NOP`, `HLT`. Everything else falls back to one
   interpreter step, then re-enters. Guest state stays in the `Stjr86Cpu`
   struct throughout a block (rbx=Frame*, r12=_mem, r13=cpu*). Self-modifying
   code handled via `jitWriteHook` (interpreter writes) and a `jitStoreHook`
   call after every JIT store. Gate met: 14 differential tests in
   `stjr86jit_test.cpp` all pass; boot smoke test holds 60 fps for 20 s.
3. **Hot-path completion** -- EMS-guarded memory ops, REP helpers, block
   linking/chaining, budget/IRQ integration with `runSlice`, cache sizing.
4. **Long tail (only if profiling demands)** -- `66`-prefix ops,
   shift/rotate quirk emission, native REP loops. Behind a config toggle,
   default off until soaked.
5. **ARM64 backend** -- optional; interpreter fallback until then.

## Risks

- **Self-modifying code** -- page-bitmap invalidation; the game installs
  interrupt handlers (IVT writes, not code-page writes).
- **EMS aliasing** -- guard + flush-on-remap.
- **Interrupt timing** -- block-boundary delivery is coarser than
  instruction-boundary; cap block length (e.g. <= 32 instructions) if the
  game proves tick-sensitive.
- **Flag quirks** -- helper-fallback design preserves correctness by
  construction.
