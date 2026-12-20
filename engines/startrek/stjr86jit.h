// ScummVM - Graphic Adventure Engine
// Copyright (C) 2026 ScummVM contributors
// SPDX-License-Identifier: GPL-2.0-or-later
//
// stjr86jit.h — x86-64 JIT for the STJR 8086 core (see JIT_PLAN.md).
//
// Phase 2a design: guest architectural state lives in the Stjr86Cpu struct in
// memory throughout a block (no cross-instruction register caching).  Each
// translated instruction loads its operands from memory, computes, and stores
// back.  Untranslated opcodes fall back to one interpreter step() and re-enter
// via the cache.  Blocks end at unconditional control flow; taken conditional
// branches exit to the runtime, which looks up (or translates) the next block.

#ifndef STARTREK_STJR86JIT_H
#define STARTREK_STJR86JIT_H

#include "stjr86.h"

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>
#include <array>

namespace Startrek {

class Stjr86Jit {
public:
	Stjr86Jit();
	~Stjr86Jit();

	// Run up to maxInstr guest instructions.  Returns the number executed,
	// -1 if declined (caller should use the interpreter), or -2 if control
	// reached CS==0xF000 (caller runs the ROM-stub intercept, then re-enters).
	// *stopped is set if the CPU halted (HLT) or hit an unsupported opcode.
	// ipMin/ipMax track the linear PCs of the blocks executed (park heuristic).
	int run(Stjr86Cpu &cpu, int maxInstr, uint32_t &ipMin, uint32_t &ipMax, bool *stopped);

	// Flush cached blocks whose code page contains linearAddr (self-modifying
	// code).  Called from the CPU's writeMem* paths when a JIT is active.
	void invalidate(uint32_t linearAddr);
	void flushAll();

	size_t blockCount() const { return _blocks.size(); }

	struct Frame {
		Stjr86Cpu *cpu = nullptr;
		int budget = 0;
		int executed = 0;
		uint32_t ipMin = 0xFFFFFFFFu;
		uint32_t ipMax = 0;
		bool stopped = false;
		bool f000 = false;
		bool declined = false;
	};

public:
	struct Block {
		uint8_t *code = nullptr;
		size_t size = 0;
		uint32_t linear = 0;   // entry linear PC
		uint32_t guestLen = 0; // guest bytes consumed by this block
		uint16_t instrCount = 0;
	};

	Block *lookup(uint32_t linear);
	Block *translate(Stjr86Cpu &cpu, uint32_t linear);

private:

	uint8_t *_codeBase = nullptr;  // RWX code cache
	size_t _cacheSize = 0;
	size_t _cacheUsed = 0;
	uint8_t *_entryStub = nullptr;
	bool _disabled = false;

	std::unordered_map<uint32_t, Block> _blocks;  // keyed by linear PC
	// Page (addr >> 12) -> (linear, guestLen) of blocks spanning that page, so
	// invalidate() range-checks without a hash lookup and only erases on a
	// hit.  A flat array (guest memory is 32 MB = 8192 pages) avoids a hash
	// lookup on every store; _pagesReady guards the one-time allocation.
	std::vector<std::vector<std::pair<uint32_t, uint32_t>>> _pages;
	// Per-page bitmap of bytes covered by a translated block (8192 pages x
	// 4096 bits).  invalidate() tests one bit before scanning the page's
	// blocks, so stores to data/stack (the overwhelming majority) cost one
	// array access instead of a block scan.
	std::vector<std::array<uint64_t, 64>> _codeBitmap;
	bool _pagesReady = false;

};

extern void stjr86JitWriteHook(uint32_t addr);

} // namespace Startrek

#endif
